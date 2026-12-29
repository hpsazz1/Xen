#include "auto_stop/cycle_timing_catalog.h"
#include <nlohmann/json.hpp>
#include <fstream>
#include <set>
#include <stdexcept>

namespace auto_stop_cycle {
namespace {
using Json = nlohmann::json;
bool read_timing(const Json& row, AutoStopCycleTiming& output) {
    if (!row.is_object() || row.size() != 6 + row.count("recovery_wait_ms")) return false;
    const auto get = [&](const char* key, int& value, int maximum = 800) {
        if (!row.contains(key) || !row.at(key).is_number_integer() ||
            row.at(key).is_number_float() || !row.at(key).is_number()) return false;
        if (row.at(key) < 0 || row.at(key) > maximum) return false;
        value = row.at(key).get<int>();
        return true;
    };
    AutoStopCycleTiming timing;
    if (!get("first_move_ms", timing.first_move_ms, kMaxCycleFirstMoveMs) ||
        !get("first_counter_ms", timing.first_counter_ms, kMaxCycleFirstCounterMs) ||
        !get("first_delay_ms", timing.first_delay_ms, kMaxCycleFirstDelayMs) ||
        !get("cycle_move_ms", timing.cycle_move_ms, kMaxCycleMoveMs) ||
        !get("cycle_counter_ms", timing.cycle_counter_ms, kMaxCycleCounterMs) ||
        !get("cycle_delay_ms", timing.cycle_delay_ms, kMaxCycleDelayMs) ||
        (row.contains("recovery_wait_ms") && !get("recovery_wait_ms", timing.recovery_wait_ms, kMaxCycleRecoveryWaitMs)) ||
        !valid_auto_stop_cycle_timing(timing)) return false;
    output = timing;
    return true;
}
}

bool load(const std::filesystem::path& path, Catalog& output, std::string& error) noexcept {
    try {
        error.clear();
        std::ifstream file(path, std::ios::binary);
        if (!file) { error = "无法打开急停循环时序资料"; return false; }
        std::string text(65537, '\0');
        file.read(text.data(), static_cast<std::streamsize>(text.size()));
        text.resize(static_cast<std::size_t>(file.gcount()));
        if (file.bad() || text.size() > 65536) { error = "急停循环时序资料读取失败或超过64KiB"; return false; }
        std::vector<std::set<std::string>> keys;
        const auto json = Json::parse(text, [&](int depth, Json::parse_event_t event, Json& parsed) {
            if (depth > 8) throw std::runtime_error("depth");
            if (event == Json::parse_event_t::object_start) keys.emplace_back();
            if (event == Json::parse_event_t::key && !keys.back().insert(parsed.get<std::string>()).second)
                throw std::runtime_error("duplicate key");
            if (event == Json::parse_event_t::object_end) keys.pop_back();
            return true;
        });
        if (!json.is_object() || json.size() != 3 || !json.contains("schema_version") ||
            !json.at("schema_version").is_number_integer() || json.at("schema_version").get<int>() != 1 ||
            !json.contains("revision") || !json.at("revision").is_number_unsigned() ||
            json.at("revision").get<std::uint64_t>() == 0 ||
            !json.contains("profiles") || !json.at("profiles").is_array() ||
            json.at("profiles").size() > 64) {
            error = "急停循环时序资料版本、修订或profiles字段无效"; return false;
        }
        Catalog candidate;
        candidate.revision = json.at("revision").get<std::uint64_t>();
        std::set<std::string> seen;
        for (const auto& row : json.at("profiles")) {
            if (!row.is_object() || !row.contains("weapon_id") || !row.at("weapon_id").is_string() ||
                row.size() < 2 || row.size() > 5) {
                error = "急停循环时序条目须包含weapon_id及可选a/d方向参数"; return false;
            }
            const auto id = row.at("weapon_id").get_ref<const std::string&>();
            if (id.empty() || id.size() > 32 || !seen.insert(id).second) {
                error = "急停循环时序武器标识为空、过长或重复"; return false;
            }
            WeaponEntry entry; entry.canonical_id = id;
            for (const auto& [key, value] : row.items()) {
                if (key == "weapon_id") continue;
                if (key == "shot_hold_ms" || key == "fire_interval_ms") {
                    const bool hold = key == "shot_hold_ms";
                    if (!value.is_number_integer() || value < 1 || value > (hold ? 500 : 2000)) {
                        error = "点射保持或间隔超出范围"; return false;
                    }
                    (hold ? entry.shot_hold_ms : entry.fire_interval_ms) = value.get<int>();
                    continue;
                }
                if (key == "a") { if (!read_timing(value, entry.a)) { error = "A向急停循环时序字段或范围无效"; return false; } entry.has_a = true; }
                else if (key == "d") { if (!read_timing(value, entry.d)) { error = "D向急停循环时序字段或范围无效"; return false; } entry.has_d = true; }
                else { error = "急停循环时序条目含未知字段"; return false; }
            }
            if (entry.fire_interval_ms && entry.fire_interval_ms < entry.shot_hold_ms) {
                error = "点射间隔短于保持时间"; return false;
            }
            if (!entry.has_a && !entry.has_d) {
                error = "急停循环时序条目至少需提供a或d之一"; return false;
            }
            candidate.profiles.push_back(std::move(entry));
        }
        output = std::move(candidate);
        return true;
    } catch (...) {
        error = "急停循环时序资料解析失败";
        return false;
    }
}
}
