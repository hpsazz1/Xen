#include "movement/timeline.h"
#include "common/timing.h"
#include "log/log.h"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <stdexcept>
#include <thread>

namespace movement::timeline {
namespace {
constexpr int kMaxTime = 60000;
constexpr std::array<const char*, 7> kKeys{"W", "A", "S", "D", "SPACE", "CTRL", "SHIFT"};
constexpr std::array<const char*, 27> kByMapFields{
    "name_zh", "source_id", "source_url", "standing_image_url", "standing_image_file",
    "recommended_throw_time", "usage_count_3m", "usage_rate_3m", "usage_count_total",
    "recent_throws_30d", "sybz", "source_updated", "source_published", "retrieved_date",
    "command", "instructions", "movement", "keys_text", "spawn_priority", "side",
    "spawn_number_source", "destination_name", "intermediate_targets", "details_complete",
    "origin", "verification", "input_timeline"};
bool ack(const KeyboardReceipt& r) { return r.disposition == KeyboardDisposition::ACKNOWLEDGED; }
bool ack(const ButtonReceipt& r) { return r.disposition == ButtonDisposition::ACKNOWLEDGED; }
void fields(const nlohmann::json& j, std::initializer_list<const char*> allowed,
            std::initializer_list<const char*> optional = {}) {
    auto expected = allowed.size();
    for (auto name : optional) if (j.contains(name)) ++expected;
    if (!j.is_object() || j.size() != expected) throw std::runtime_error("方案字段缺失或包含未知字段");
    for (auto name : allowed) if (!j.contains(name)) throw std::runtime_error("方案缺少必要字段");
}
int integer(const nlohmann::json& j) {
    if (!j.is_number_integer() || j < -1 || j > kMaxTime) throw std::runtime_error("毫秒数或整数参数超出范围");
    return j.get<int>();
}
int counts(const nlohmann::json& j) {
    if (!j.is_number_integer() || j < -1000000 || j > 1000000) throw std::runtime_error("位移或滚轮参数超过1000000 counts");
    return j.get<int>();
}
void validate_by_map_metadata(const nlohmann::json& metadata) {
    if (!metadata.is_object()) throw std::runtime_error("by-map 元数据必须为对象");
    if (metadata.empty()) return;
    if (metadata.dump().size() > 65536) throw std::runtime_error("by-map 元数据超过64KiB");
    for (const auto& [key, value] : metadata.items()) {
        const bool known = std::any_of(kByMapFields.begin(), kByMapFields.end(),
            [&](const char* field) { return key == field; });
        if (!known) throw std::runtime_error("by-map 元数据包含未知字段");
    }
    const auto text = [&](const char* key, bool nullable, std::size_t limit) {
        if (!metadata.contains(key)) return;
        const auto& value = metadata.at(key);
        if (value.is_null()) {
            if (!nullable) throw std::runtime_error("by-map 文本字段不能为空");
            return;
        }
        if (!value.is_string() || value.get_ref<const std::string&>().size() > limit)
            throw std::runtime_error("by-map 文本字段无效或超过长度限制");
    };
    const auto number = [&](const char* key, bool nullable, double minimum, double maximum, bool integer_only) {
        if (!metadata.contains(key)) return;
        const auto& value = metadata.at(key);
        if (value.is_null()) {
            if (!nullable) throw std::runtime_error("by-map 数值字段不能为空");
            return;
        }
        if (integer_only ? !value.is_number_integer() : !value.is_number())
            throw std::runtime_error("by-map 数值字段类型无效");
        const auto parsed = value.get<double>();
        if (!std::isfinite(parsed) || parsed < minimum || parsed > maximum)
            throw std::runtime_error("by-map 数值字段超出范围");
    };
    const auto boolean = [&](const char* key, bool nullable) {
        if (!metadata.contains(key)) return;
        const auto& value = metadata.at(key);
        if (value.is_null() && nullable) return;
        if (!value.is_boolean()) throw std::runtime_error("by-map 布尔字段类型无效");
    };
    text("name_zh", false, 512);
    text("source_id", false, 256);
    text("source_url", false, 2048);
    text("standing_image_url", true, 2048);
    text("standing_image_file", true, 512);
    text("recommended_throw_time", true, 32);
    number("usage_count_3m", false, 0, 1e9, true);
    number("usage_rate_3m", false, 0, 100, false);
    number("usage_count_total", false, 0, 1e9, true);
    number("recent_throws_30d", true, 0, 1e9, true);
    number("sybz", false, 0, 1, true);
    text("source_updated", true, 64);
    text("source_published", true, 64);
    text("retrieved_date", false, 64);
    text("command", false, 2048);
    text("movement", false, 128);
    text("keys_text", false, 256);
    boolean("spawn_priority", true);
    text("side", true, 16);
    number("spawn_number_source", true, 0, 1000, true);
    text("destination_name", true, 512);
    boolean("details_complete", false);
    text("origin", false, 128);
    text("verification", false, 128);
    if (metadata.contains("instructions")) {
        const auto& instructions = metadata.at("instructions");
        if (!instructions.is_array() || instructions.size() > 64)
            throw std::runtime_error("by-map 说明字段必须为最多64项的字符串数组");
        for (const auto& item : instructions)
            if (!item.is_string() || item.get_ref<const std::string&>().size() > 1024)
                throw std::runtime_error("by-map 说明字段包含无效字符串");
    }
    if (metadata.contains("intermediate_targets")) {
        const auto& points = metadata.at("intermediate_targets");
        if (!points.is_array() || points.size() > 1024)
            throw std::runtime_error("by-map 中间目标必须为最多1024项的数组");
        for (const auto& point : points) {
            if (!point.is_array() || point.empty()) throw std::runtime_error("by-map 中间目标点无效");
            for (const auto& coordinate : point)
                if (!coordinate.is_number() || !std::isfinite(coordinate.get<double>()))
                    throw std::runtime_error("by-map 中间目标坐标无效");
        }
    }
}
int mask_start(const Plan& p) {
    if (p.mask.start_ms >= 0) return p.mask.start_ms;
    int start = kMaxTime;
    for (const auto& a : p.actions)
        if (a.kind == ActionKind::KEY && a.key == Key::SPACE) start = std::min(start, a.start_ms);
    return start;
}
bool fully_masked(const Plan& p, const Action& key) {
    if (!key.physical || static_cast<unsigned>(key.key) >= 4) return false;
    std::vector<std::pair<int, int>> intervals;
    const int bit = 1 << static_cast<unsigned>(key.key);
    if (p.mask.enabled && (p.mask.wasd & bit)) {
        const int begin = mask_start(p);
        intervals.emplace_back(begin, p.mask.duration_ms ? begin + p.mask.duration_ms : duration_ms(p));
    }
    for (const auto& a : p.actions)
        if (a.kind == ActionKind::MASK && a.key == key.key) intervals.emplace_back(a.start_ms, a.start_ms + a.duration_ms);
    std::sort(intervals.begin(), intervals.end());
    int covered = key.start_ms;
    for (const auto& interval : intervals) {
        if (interval.first > covered) break;
        covered = std::max(covered, interval.second);
        if (covered >= key.start_ms + key.duration_ms) return true;
    }
    return false;
}
}
int duration_ms(const Plan& p) noexcept {
    int end = 0;
    for (const auto& a : p.actions)
        if (a.start_ms >= 0 && a.start_ms <= kMaxTime && a.duration_ms > 0 && a.duration_ms <= kMaxTime)
            end = std::max(end, a.start_ms + a.duration_ms);
    return end;
}
int pin_hold_cut_ms(const Plan& p) noexcept {
    int min_button_end = kMaxTime + 1;
    int min_followup_start = kMaxTime + 1;
    for (const auto& a : p.actions) {
        if (a.start_ms < 0 || a.duration_ms <= 0 || a.start_ms > kMaxTime) continue;
        if (a.kind == ActionKind::BUTTON && a.start_ms == 0) {
            min_button_end = std::min(min_button_end, a.start_ms + a.duration_ms);
        } else if (a.start_ms > 0) {
            min_followup_start = std::min(min_followup_start, a.start_ms);
        }
    }
    if (min_button_end > kMaxTime) return 0;
    return std::min(min_button_end, min_followup_start);
}
std::string plan_team(const Plan& p) {
    if (!p.team.empty()) return p.team;
    const auto title = " " + p.name;
    for (const auto* side : {"CT", "T"}) {
        const std::string token = std::string(" ") + side;
        const auto start = title.find(token);
        if (start == std::string::npos) continue;
        const auto suffix = title.substr(start + token.size());
        if ((!suffix.empty() && suffix.front() >= '0' && suffix.front() <= '9') || suffix.starts_with("来源")) return side;
    }
    return {};
}
bool validate_plan(const Plan& p, std::string& error) noexcept {
    try {
        error.clear();
        if (p.name.empty() || p.name.size() > 256 || p.map.size() > 256 || p.location.size() > 256 ||
            p.voice_command.size() > 256 || p.notes.size() > 4096)
            throw std::runtime_error("名称不能为空，名称/地图/点位/口令最多256字节，说明最多4096字节");
        if (p.tactics.size() > 2048)
            throw std::runtime_error("后续打法说明最多2048字节");
        validate_by_map_metadata(p.by_map);
        if (!p.team.empty() && p.team != "T" && p.team != "CT")
            throw std::runtime_error("方案阵营只能为空、T或CT");
        if (p.actions.empty() || p.actions.size() > 16384) throw std::runtime_error("方案需要1至16384个动作");
        for (std::size_t i = 0; i < p.actions.size(); ++i) {
            const auto& a = p.actions[i];
            if (a.start_ms < 0 || a.duration_ms < 1 || a.start_ms > kMaxTime || a.duration_ms > kMaxTime - a.start_ms)
                throw std::runtime_error("动作时长必须为正整数，整段最多60000毫秒");
            if (a.kind == ActionKind::KEY) {
                if (static_cast<unsigned>(a.key) >= kKeys.size()) throw std::runtime_error("不支持的按键");
            } else if (a.kind == ActionKind::TURN) {
                if (!std::isfinite(a.angle_degrees) || a.angle_degrees == 0 || std::abs(a.angle_degrees) > 360)
                    throw std::runtime_error("旋转角度必须在-360至360度内且不能为零");
                for (std::size_t n = 0; n < i; ++n) {
                    const auto& b = p.actions[n];
                    if (b.kind == ActionKind::TURN && a.start_ms < b.start_ms + b.duration_ms && b.start_ms < a.start_ms + a.duration_ms)
                        throw std::runtime_error("鼠标旋转动作不能重叠");
                }
            } else if (a.kind == ActionKind::MASK) {
                if (static_cast<unsigned>(a.key) >= 4) throw std::runtime_error("屏蔽动作只支持WASD");
            } else if (a.kind == ActionKind::MOVE) {
                if (std::abs(static_cast<long long>(a.dx)) > 1000000 || std::abs(static_cast<long long>(a.dy)) > 1000000)
                    throw std::runtime_error("单次位移超过1000000 counts");
            } else if (a.kind == ActionKind::WHEEL) {
                if (!a.wheel || a.wheel < -127 || a.wheel > 127) throw std::runtime_error("单次滚轮必须为-127至127个刻度且非零");
            } else if (a.kind == ActionKind::BUTTON) {
                if (a.button != Button::LEFT && a.button != Button::RIGHT)
                    throw std::runtime_error("按钮只支持鼠标左键和右键");
                if (a.physical) throw std::runtime_error("鼠标按钮暂不支持物理录制轨道");
            } else throw std::runtime_error("不支持的动作类型");
        }
        if (p.mask.wasd < 0 || p.mask.wasd > 15 || p.mask.start_ms < -1 || p.mask.start_ms > kMaxTime ||
            p.mask.duration_ms < 0 || p.mask.duration_ms > kMaxTime)
            throw std::runtime_error("物理按键屏蔽参数超出范围");
        if (p.mask.enabled && p.mask.wasd && p.mask.start_ms >= 0 && p.mask.start_ms >= duration_ms(p))
            throw std::runtime_error("屏蔽起点必须位于动作范围内");
        if (p.mask.enabled && p.mask.wasd && p.mask.duration_ms && mask_start(p) + p.mask.duration_ms > duration_ms(p))
            throw std::runtime_error("屏蔽区间不能超过动作结束时间");
        return true;
    } catch (const std::exception& e) { error = e.what(); return false; }
}
bool parse_plan(const nlohmann::json& j, Plan& out, std::string& error) noexcept {
    try {
        const int version = integer(j.at("schema_version"));
        if (version != 1 && version != 2 && version != 3) throw std::runtime_error("不支持的方案版本");
        if (version == 3)
            fields(j, {"schema_version", "name", "map", "location", "notes", "voice_command", "actions", "mask"},
                {"team", "crouch", "tactics", "name_zh", "source_id", "source_url",
                 "standing_image_url", "standing_image_file", "recommended_throw_time",
                 "usage_count_3m", "usage_rate_3m", "usage_count_total", "recent_throws_30d",
                 "sybz", "source_updated", "source_published", "retrieved_date", "command",
                 "instructions", "movement", "keys_text", "spawn_priority", "side",
                 "spawn_number_source", "destination_name", "intermediate_targets",
                 "details_complete", "origin", "verification", "input_timeline"});
        else fields(j, {"schema_version", "name", "map", "location", "notes", "actions", "mask"});
        Plan p;
        p.name = j.at("name").get<std::string>(); p.map = j.at("map").get<std::string>();
        if (version == 3) p.voice_command = j.at("voice_command").get<std::string>();
        if (version == 3 && j.contains("team")) p.team = j.at("team").get<std::string>();
        if (version == 3 && j.contains("crouch")) p.crouch = j.at("crouch").get<bool>();
        if (version == 3 && j.contains("tactics")) {
            if (!j.at("tactics").is_string()) throw std::runtime_error("后续打法说明必须为字符串");
            p.tactics = j.at("tactics").get<std::string>();
        }
        if (version == 3) {
            for (const auto* field : kByMapFields)
                if (j.contains(field)) p.by_map[field] = j.at(field);
        }
        p.location = j.at("location").get<std::string>(); p.notes = j.at("notes").get<std::string>();
        const auto& list = j.at("actions");
        if (!list.is_array() || list.size() > 16384) throw std::runtime_error("动作必须是最多16384项的数组");
        for (const auto& item : list) {
            Action a;
            const auto type = item.at("type").get<std::string>();
            if (type == "key" || (version >= 2 && type == "mask")) {
                if (version >= 2 && type == "key" && item.contains("physical")) {
                    fields(item, {"type", "key", "start_ms", "duration_ms", "physical"});
                    a.physical = item.at("physical").get<bool>();
                } else fields(item, {"type", "key", "start_ms", "duration_ms"});
                if (type == "mask") a.kind = ActionKind::MASK;
                const auto key = item.at("key").get<std::string>();
                const auto found = std::find(kKeys.begin(), kKeys.end(), key);
                if (found == kKeys.end()) throw std::runtime_error("不支持的按键名称");
                a.key = static_cast<Key>(found - kKeys.begin());
            } else if (type == "turn") {
                fields(item, {"type", "angle_degrees", "start_ms", "duration_ms"});
                a.kind = ActionKind::TURN;
                if (!item.at("angle_degrees").is_number()) throw std::runtime_error("角度必须是数字");
                a.angle_degrees = item.at("angle_degrees").get<double>();
            } else if (version >= 2 && type == "move") {
                fields(item, {"type", "dx", "dy", "start_ms", "duration_ms"});
                a.kind = ActionKind::MOVE; a.dx = counts(item.at("dx")); a.dy = counts(item.at("dy"));
            } else if (version >= 2 && type == "wheel") {
                fields(item, {"type", "wheel", "start_ms", "duration_ms"});
                a.kind = ActionKind::WHEEL; a.wheel = counts(item.at("wheel"));
            } else if (version >= 3 && type == "button") {
                fields(item, {"type", "button", "start_ms", "duration_ms"});
                const auto button = item.at("button").get<std::string>();
                if (button != "left" && button != "right") throw std::runtime_error("不支持的鼠标按钮");
                a.kind = ActionKind::BUTTON; a.button = button == "left" ? Button::LEFT : Button::RIGHT;
            } else throw std::runtime_error("不支持的动作类型");
            a.start_ms = integer(item.at("start_ms")); a.duration_ms = integer(item.at("duration_ms"));
            p.actions.push_back(a);
        }
        const auto& m = j.at("mask"); fields(m, {"enabled", "wasd", "start_ms", "duration_ms"});
        p.mask.enabled = m.at("enabled").get<bool>(); p.mask.wasd = integer(m.at("wasd"));
        p.mask.start_ms = integer(m.at("start_ms")); p.mask.duration_ms = integer(m.at("duration_ms"));
        if (!validate_plan(p, error)) return false;
        out = std::move(p); return true;
    } catch (const std::exception& e) { error = e.what(); return false; }
}
nlohmann::json plan_json(const Plan& p) {
    std::string error;
    if (!validate_plan(p, error)) throw std::invalid_argument(error);
    auto actions = nlohmann::json::array();
    for (const auto& a : p.actions) {
        nlohmann::json item{{"start_ms", a.start_ms}, {"duration_ms", a.duration_ms}};
        if (a.kind == ActionKind::KEY || a.kind == ActionKind::MASK) {
            item["type"] = a.kind == ActionKind::KEY ? "key" : "mask"; item["key"] = kKeys[static_cast<unsigned>(a.key)];
            if (a.kind == ActionKind::KEY && a.physical) item["physical"] = true;
        } else if (a.kind == ActionKind::TURN) { item["type"] = "turn"; item["angle_degrees"] = a.angle_degrees; }
        else if (a.kind == ActionKind::MOVE) { item["type"] = "move"; item["dx"] = a.dx; item["dy"] = a.dy; }
        else if (a.kind == ActionKind::BUTTON) { item["type"] = "button"; item["button"] = a.button == Button::LEFT ? "left" : "right"; }
        else { item["type"] = "wheel"; item["wheel"] = a.wheel; }
        actions.push_back(std::move(item));
    }
    nlohmann::json result{{"schema_version", 3}, {"name", p.name}, {"map", p.map}, {"location", p.location}, {"notes", p.notes},
        {"voice_command", p.voice_command},
        {"actions", actions}, {"mask", {{"enabled", p.mask.enabled}, {"wasd", p.mask.wasd},
            {"start_ms", p.mask.start_ms}, {"duration_ms", p.mask.duration_ms}}}};
    if (!p.team.empty()) result["team"] = p.team;
    if (p.crouch) result["crouch"] = true;
    if (!p.tactics.empty()) result["tactics"] = p.tactics;
    for (const auto* field : kByMapFields)
        if (p.by_map.contains(field)) result[field] = p.by_map.at(field);
    return result;
}

bool validate_output(const IMouseController& device, const Plan& p,
                     const movement::Config& scale, std::string& error) noexcept {
    try {
        if (!validate_plan(p, error)) return false;
        const double degrees_per_count = scale.sensitivity * scale.yaw_degrees_per_count;
        if (!std::isfinite(degrees_per_count) || degrees_per_count <= 0 ||
            !std::isfinite(scale.sensitivity) || scale.sensitivity <= 0 || scale.yaw_degrees_per_count <= 0)
            throw std::runtime_error("灵敏度和每count角度必须为有限正数");
        if (!device.supports_wasd_keyboard()) throw std::runtime_error("设备不支持身法键盘输出");
        if (p.crouch && !device.supports_left_ctrl_key()) throw std::runtime_error("设备不支持Left Ctrl");
        for (const auto& a : p.actions) {
            if (a.kind == ActionKind::TURN && std::abs(a.angle_degrees / degrees_per_count) > 1000000)
                throw std::runtime_error("单次旋转超过1000000 counts，请检查灵敏度");
            if (a.kind == ActionKind::KEY && a.key == Key::CTRL && !device.supports_left_ctrl_key())
                throw std::runtime_error("设备不支持Left Ctrl");
            if (a.kind == ActionKind::KEY && a.key == Key::SHIFT && !device.supports_left_shift_key())
                throw std::runtime_error("设备不支持Left Shift");
            if (a.kind == ActionKind::BUTTON && !device.supports_left_button())
                throw std::runtime_error("设备不支持鼠标按钮输出");
        }
        return true;
    } catch (const std::exception& e) { error = e.what(); }
      catch (...) { error = "身法方案或输出能力校验异常"; }
    return false;
}

Result run_plan(IMouseController& device, const Plan& p, const movement::Config& scale, const Callbacks& callbacks) noexcept {
    Result result;
    bool debt = false;
    std::array<bool, 2> button_debt{};
    int space_lead_ms = 0;
    int freezetime_wait_ms = 0;
    const auto run_begin = std::chrono::steady_clock::now();
    try {
        if (!validate_output(device, p, scale, result.error)) return result;
        const double degrees_per_count = scale.sensitivity * scale.yaw_degrees_per_count;
        std::vector<int> sent(p.actions.size(), 0);
        std::vector<int> sent_y(p.actions.size(), 0);
        std::vector<bool> seen(p.actions.size(), false);
        const auto allowed = [&] {
            return callbacks.permitted && callbacks.permitted() && (!callbacks.canceled || !callbacks.canceled());
        };
        bool first_output = true;
        const auto admit_output = [&] {
            if (!allowed() || (first_output && callbacks.first_output_permitted && !callbacks.first_output_permitted())) {
                result.outcome = Outcome::CANCELED;
                throw std::runtime_error("动作输出许可或首次画面复核已失效");
            }
            first_output = false;
        };
        const auto command = [&](auto operation) {
            admit_output();
            debt = true;
            if (!ack(operation())) throw std::runtime_error("身法键盘操作未确认");
        };
        const auto button_command = [&](unsigned button, bool down) {
            admit_output();
            // 未确认的按下同样承担释放责任，且左右按钮各自清理。
            button_debt[button] = true;
            const auto receipt = button == 0 ? device.set_left_button(down) : device.set_right_button(down);
            if (!ack(receipt)) throw std::runtime_error("鼠标按钮操作未确认");
        };
        using Clock = std::chrono::steady_clock;
        auto begin = Clock::now();
        const auto action_end_ms = [&](const Action& a) noexcept -> int {
            int end = a.start_ms + a.duration_ms;
            if (a.kind == ActionKind::KEY && a.key == Key::SPACE && a.duration_ms < 80) {
                const bool paired_with_button_release = std::any_of(
                    p.actions.begin(), p.actions.end(), [&](const Action& b) {
                        return b.kind == ActionKind::BUTTON &&
                            std::abs((b.start_ms + b.duration_ms) - a.start_ms) <= 5;
                    });
                if (paired_with_button_release) end = a.start_ms + 80;
            }
            return end;
        };
        const bool has_space_action = std::any_of(
            p.actions.begin(), p.actions.end(),
            [](const Action& a) { return a.kind == ActionKind::KEY && a.key == Key::SPACE; });
        int total = duration_ms(p);
        for (const auto& a : p.actions) total = std::max(total, action_end_ms(a));
        const int mask_begin = mask_start(p);
        const int mask_end = p.mask.duration_ms ? mask_begin + p.mask.duration_ms : total;
        int keys = 0, masked = 0; bool space = false, ctrl = false, shift = false;
        std::array<bool, 2> buttons{};
        const int pin_cut = callbacks.pin_hold_active ? pin_hold_cut_ms(p) : 0;
        if (pin_cut > 0) {
            if (!allowed()) { result.outcome = Outcome::CANCELED; result.error = "身法执行已取消或输出许可撤回"; }
            else if (!callbacks.pin_hold_active()) {
                result.outcome = Outcome::CANCELED;
                result.early_pin_release = true;
                result.error = "松开下键过早，未进入拉环；请按住下键拉环，松开后再投掷";
            } else {
                // 开场静态拉环：施加 t=0 的屏蔽、姿态键与鼠标拉环按钮，持续保持直至松开下键。
                int pin_mask = p.mask.enabled && 0 >= mask_begin && 0 < mask_end ? p.mask.wasd : 0;
                for (const auto& a : p.actions)
                    if (a.kind == ActionKind::MASK && a.start_ms == 0 && a.duration_ms > 0)
                        pin_mask |= 1 << static_cast<unsigned>(a.key);
                if (pin_mask) {
                    for (int bit = 1; bit <= 8; bit <<= 1) if (pin_mask & bit)
                        command([&] { return device.set_wasd_mask(static_cast<std::uint8_t>(bit), true); });
                    masked |= pin_mask;
                }
                int pin_keys = 0; bool pin_space = false, pin_ctrl = p.crouch, pin_shift = false;
                std::array<bool, 2> pin_buttons{};
                for (std::size_t i = 0; i < p.actions.size(); ++i) {
                    const auto& a = p.actions[i];
                    if (a.start_ms != 0) continue;
                    if (a.kind == ActionKind::KEY) {
                        seen[i] = true;
                        if (a.physical && static_cast<unsigned>(a.key) < 4 && (pin_mask & (1 << static_cast<unsigned>(a.key)))) continue;
                        if (a.key == Key::SPACE) pin_space = true;
                        else if (a.key == Key::CTRL) pin_ctrl = true;
                        else if (a.key == Key::SHIFT) pin_shift = true;
                        else pin_keys |= 1 << static_cast<unsigned>(a.key);
                    } else if (a.kind == ActionKind::BUTTON) {
                        seen[i] = true;
                        pin_buttons[static_cast<unsigned>(a.button)] = true;
                    }
                }
                if (pin_shift && !shift) { command([&] { return device.set_left_shift_key(true); }); shift = true; }
                if (keys != pin_keys) { command([&] { return device.set_wasd_keyboard(static_cast<std::uint8_t>(pin_keys)); }); keys = pin_keys; }
                if (space != pin_space) { command([&] { return device.set_space_key(pin_space); }); space = pin_space; }
                if (ctrl != pin_ctrl) { command([&] { return device.set_left_ctrl_key(pin_ctrl); }); ctrl = pin_ctrl; }
                for (unsigned button = 0; button < pin_buttons.size(); ++button)
                    if (pin_buttons[button] && !buttons[button]) {
                        button_command(button, true); buttons[button] = true;
                    }
                constexpr int kMaxPinHoldMs = 30000;
                const auto pin_begin = Clock::now();
                int last_pin_report_ms = -50;
                for (;;) {
                    if (!allowed()) { result.outcome = Outcome::CANCELED; result.error = "拉环已取消或输出许可撤回"; break; }
                    if (!callbacks.pin_hold_active()) {
                        // 出生点跳投冻结期末尾保护：仍在 FREEZETIME 时保持拉环最多等待 350ms，避免早松下键被吞跳跃。
                        if (has_space_action && callbacks.in_freezetime && callbacks.in_freezetime()) {
                            const auto wait_begin = Clock::now();
                            constexpr int kMaxFreezeWaitMs = 350;
                            while (allowed() && callbacks.in_freezetime()) {
                                const int waited = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                    Clock::now() - wait_begin).count());
                                if (waited >= kMaxFreezeWaitMs) break;
                                xen::common::timing::wait_high_resolution(std::chrono::milliseconds(4));
                            }
                            if (allowed() && !callbacks.in_freezetime()) {
                                xen::common::timing::wait_high_resolution(std::chrono::milliseconds(15));
                            }
                            freezetime_wait_ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                Clock::now() - wait_begin).count());
                            if (!allowed()) { result.outcome = Outcome::CANCELED; result.error = "拉环已取消或输出许可撤回"; break; }
                        }
                        // 用户释放下键：立即把时间轴推进到 pin_cut，直接衔接跳投/W/松键等后续动作。
                        begin = Clock::now() - std::chrono::milliseconds(pin_cut);
                        break;
                    }
                    const int held_ms = static_cast<int>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - pin_begin).count());
                    if (held_ms >= kMaxPinHoldMs) {
                        result.outcome = Outcome::CANCELED;
                        result.error = "拉环保持超过 30 秒安全上限，已自动取消并释放输入";
                        break;
                    }
                    if (callbacks.pin_hold_progress && held_ms >= last_pin_report_ms + 50) {
                        last_pin_report_ms = held_ms;
                        callbacks.pin_hold_progress(held_ms);
                    }
                    xen::common::timing::wait_high_resolution(std::chrono::milliseconds(1));
                }
            }
        }
        if (result.outcome != Outcome::CANCELED) for (;;) {
            if (!allowed()) { result.outcome = Outcome::CANCELED; result.error = "身法执行已取消或输出许可撤回"; break; }
            const double elapsed = std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
            int want_mask = p.mask.enabled && elapsed >= mask_begin && elapsed < mask_end ? p.mask.wasd : 0;
            for (const auto& a : p.actions)
                if (a.kind == ActionKind::MASK && elapsed >= a.start_ms && elapsed < a.start_ms + a.duration_ms)
                    want_mask |= 1 << static_cast<unsigned>(a.key);
            if ((want_mask & ~masked) && elapsed < total) {
                for (int bit = 1; bit <= 8; bit <<= 1) if (want_mask & ~masked & bit)
                    command([&] { return device.set_wasd_mask(static_cast<std::uint8_t>(bit), true); });
                masked |= want_mask;
            }
            int want_keys = 0; bool want_space = false, want_ctrl = p.crouch, want_shift = false;
            for (std::size_t i = 0; i < p.actions.size(); ++i) {
                const auto& a = p.actions[i];
                if (a.kind != ActionKind::KEY) continue;
                const int a_end = action_end_ms(a);
                // 找点姿态覆盖整段；短CTRL动作不能制造提前站起或“已错过”的假故障。
                const bool already_held = a.key == Key::SPACE ? space : a.key == Key::CTRL ? (ctrl || p.crouch) :
                    a.key == Key::SHIFT ? shift :
                    (keys & (1 << static_cast<unsigned>(a.key))) != 0;
                // 完整落在其他同键持有段内的短动作已由并集满足，不制造误报。
                if (elapsed >= a_end && already_held) seen[i] = true;
                // 原始物理轨道可完整处于屏蔽内，此时没有任何应发出的按下区间。
                if (elapsed >= a_end && !seen[i] && fully_masked(p, a)) seen[i] = true;
                if (elapsed >= a_end && !seen[i] && !already_held)
                    throw std::runtime_error("调度或设备确认延迟导致整个按键区间被错过，已停止");
                if (elapsed < a.start_ms || elapsed >= a_end) continue;
                seen[i] = true;
                if (a.physical && static_cast<unsigned>(a.key) < 4 && (want_mask & (1 << static_cast<unsigned>(a.key)))) continue;
                if (a.key == Key::SPACE) want_space = true;
                else if (a.key == Key::CTRL) want_ctrl = true;
                else if (a.key == Key::SHIFT) want_shift = true;
                else want_keys |= 1 << static_cast<unsigned>(a.key);
            }
            // 先原子更新 WASD/SPACE/CTRL 与待按下的 SHIFT；结束时的 SHIFT 留到鼠标释放之后再松开，避免短暂跑动。
            const bool keep_shift = want_shift || shift;
            const bool kb_changed = (keys != want_keys) || (space != want_space) ||
                (ctrl != want_ctrl) || (want_shift && !shift);
            const bool space_rising_edge = !space && want_space;
            if (kb_changed) {
                if (device.supports_atomic_keyboard_state()) {
                    command([&] { return device.set_keyboard_state(
                        static_cast<std::uint8_t>(want_keys), want_space, want_ctrl, keep_shift); });
                    keys = want_keys;
                    space = want_space;
                    ctrl = want_ctrl;
                    shift = keep_shift;
                } else {
                    if (want_shift && !shift) { command([&] { return device.set_left_shift_key(true); }); shift = true; }
                    if (keys != want_keys) { command([&] { return device.set_wasd_keyboard(static_cast<std::uint8_t>(want_keys)); }); keys = want_keys; }
                    if (space != want_space) { command([&] { return device.set_space_key(want_space); }); space = want_space; }
                    if (ctrl != want_ctrl) { command([&] { return device.set_left_ctrl_key(want_ctrl); }); ctrl = want_ctrl; }
                }
            }
            // 跳跃与蹲姿先更新，再处理同一时刻的松鼠标；不把双键投掷顺序交给列表排列。
            std::array<bool, 2> want_buttons{};
            const double button_elapsed = elapsed;
            for (std::size_t i = 0; i < p.actions.size(); ++i) {
                const auto& a = p.actions[i];
                if (a.kind != ActionKind::BUTTON) continue;
                const auto button = static_cast<unsigned>(a.button);
                if (button_elapsed >= a.start_ms + a.duration_ms && buttons[button]) seen[i] = true;
                if (button_elapsed >= a.start_ms + a.duration_ms && !seen[i])
                    throw std::runtime_error("调度或设备确认延迟导致整个鼠标按钮区间被错过，已停止");
                if (button_elapsed < a.start_ms || button_elapsed >= a.start_ms + a.duration_ms) continue;
                seen[i] = true; want_buttons[button] = true;
            }
            const bool releasing_button =
                (buttons[0] && !want_buttons[0]) || (buttons[1] && !want_buttons[1]);
            if (space_rising_edge && releasing_button) {
                // 确定性 10ms 提前量：确保 USB 键盘端点 SPACE DOWN 严格先于鼠标端点 MOUSE1 UP 抵达 CS2。
                xen::common::timing::wait_high_resolution(std::chrono::milliseconds(10));
                space_lead_ms = 10;
            }
            std::array<unsigned, 2> button_order{0, 1};
            const auto release_at = [&](unsigned button) {
                if (!buttons[button] || want_buttons[button]) return kMaxTime + 1;
                int end = 0;
                for (const auto& a : p.actions)
                    if (a.kind == ActionKind::BUTTON && static_cast<unsigned>(a.button) == button &&
                        a.start_ms + a.duration_ms <= elapsed)
                        end = std::max(end, a.start_ms + a.duration_ms);
                return end;
            };
            // 一轮可能跨过两个释放时刻；按配方结束时间释放，不能按按钮编号颠倒先后。
            std::stable_sort(button_order.begin(), button_order.end(), [&](unsigned a, unsigned b) {
                return release_at(a) < release_at(b);
            });
            for (unsigned button : button_order)
                if (buttons[button] != want_buttons[button]) {
                    if (want_buttons[button]) {
                        const double now = std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
                        const bool still_active = std::any_of(p.actions.begin(), p.actions.end(), [&](const Action& a) {
                            return a.kind == ActionKind::BUTTON && static_cast<unsigned>(a.button) == button &&
                                now >= a.start_ms && now < a.start_ms + a.duration_ms;
                        });
                        if (!still_active) throw std::runtime_error("设备确认延迟导致鼠标按钮区间被错过，已停止");
                    }
                    button_command(button, want_buttons[button]); buttons[button] = want_buttons[button];
                }
            if (shift && !want_shift) { command([&] { return device.set_left_shift_key(false); }); shift = false; }
            // 先更新/释放这一时刻的软件键，再归还物理直通；不制造已结束方向的短暂叠加。
            if ((masked & ~want_mask) && elapsed < total) {
                for (int bit = 1; bit <= 8; bit <<= 1) if (masked & ~want_mask & bit)
                    command([&] { return device.set_wasd_mask(static_cast<std::uint8_t>(bit), false); });
                masked = want_mask;
                command([&] { return device.set_wasd_keyboard(static_cast<std::uint8_t>(keys)); });
            }
            bool turns_done = true;
            for (std::size_t i = 0; i < p.actions.size(); ++i) {
                const auto& a = p.actions[i];
                if (a.kind == ActionKind::WHEEL) {
                    if (!seen[i] && elapsed >= a.start_ms) {
                        admit_output();
                        if (!device.scroll_wheel(a.wheel)) throw std::runtime_error("身法滚轮发送失败");
                        seen[i] = true;
                    }
                    turns_done = turns_done && seen[i];
                    continue;
                }
                if (a.kind != ActionKind::TURN && a.kind != ActionKind::MOVE) continue;
                const double fraction = std::clamp((elapsed - a.start_ms) / a.duration_ms, 0.0, 1.0);
                const double full_x = a.kind == ActionKind::TURN ? a.angle_degrees / degrees_per_count : a.dx;
                const int full_y = a.kind == ActionKind::MOVE ? a.dy : 0;
                const int target = static_cast<int>(std::llround(full_x * fraction));
                const int target_y = static_cast<int>(std::llround(full_y * fraction));
                const int delta = std::clamp(target - sent[i], -32767, 32767);
                const int delta_y = std::clamp(target_y - sent_y[i], -32767, 32767);
                if (delta || delta_y) {
                    admit_output();
                    if (!device.move({delta, delta_y})) throw std::runtime_error("身法鼠标发送失败");
                    sent[i] += delta; sent_y[i] += delta_y; result.sent_dx += delta;
                }
                turns_done = turns_done && sent[i] == static_cast<int>(std::llround(full_x)) && sent_y[i] == full_y;
            }
            if (callbacks.progress) callbacks.progress({static_cast<int>(std::min(elapsed, static_cast<double>(total))), total, result.sent_dx});
            if (elapsed >= total && turns_done) { result.outcome = Outcome::COMPLETED; break; }
            // 单调时钟上的累计目标避免逐动作sleep漂移；调度精度不是游戏实际施加精度。
            xen::common::timing::wait_high_resolution(std::chrono::milliseconds(1));
        }
    } catch (const std::exception& e) { result.error = e.what(); }
      catch (...) { result.error = "身法执行发生未知异常"; }
    // 即使取消或一侧释放失败，也尝试另一侧；不再查询已撤销的输出许可。
    for (unsigned button = 0; button < button_debt.size(); ++button)
        if (button_debt[button]) {
            const bool released = ack(button == 0 ? device.set_left_button(false) : device.set_right_button(false));
            result.cleanup_known = released && result.cleanup_known;
        }
    if (button_debt[0] || button_debt[1])
        result.cleanup_known = result.cleanup_known && !device.left_button_cleanup_required() && !device.left_button_faulted();
    if (debt) result.cleanup_known = ack(device.cleanup_wasd_keyboard()) && result.cleanup_known;
    if (!result.cleanup_known) { result.outcome = Outcome::FAILED; result.error = "身法清理未确认，禁止再次输出"; }
    result.elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - run_begin).count();
    LOG_INFO("movement_timeline",
             "plan={} map={} outcome={} elapsed_ms={:.2f} target_ms={} sent_dx={} space_lead_ms={} freezetime_wait_ms={} cleanup_known={} steady_ns={}",
             p.name, p.map, static_cast<int>(result.outcome), result.elapsed_ms, duration_ms(p),
             result.sent_dx, space_lead_ms, freezetime_wait_ms, result.cleanup_known, xen::common::timing::steady_now_ns());
    return result;
}
}
