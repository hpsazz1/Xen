#include "debug_session/debug_session_internal.h"
#include "log/log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <set>
#include <stdexcept>
#include <thread>

namespace debug_session {
namespace detail {

namespace {
using namespace auto_stop_probe_detail;
std::atomic_uint64_t next_id{0};
} // namespace

Json parse_document(const std::string& text, std::size_t limit) {
    if (text.size() > limit) throw std::runtime_error("文档超过大小限制");
    std::vector<std::set<std::string>> keys;
    auto callback = [&](int depth, Json::parse_event_t event, Json& value) {
        if (depth > 32) throw std::runtime_error("文档嵌套过深");
        if (event == Json::parse_event_t::object_start) keys.emplace_back();
        if (event == Json::parse_event_t::key && !keys.back().insert(value.get<std::string>()).second)
            throw std::runtime_error("文档包含重复字段");
        if (event == Json::parse_event_t::object_end) keys.pop_back();
        return true;
    };
    return Json::parse(text, callback, true, true);
}
Json code_identity() {
    return {{"commit",XEN_DEBUG_BUILD_COMMIT},{"dirty",XEN_DEBUG_BUILD_DIRTY},{"runtime",XEN_DEBUG_RUNTIME_ID}};
}
// 投掷动作是否包含会改变站位的移动键；用于完成后提示重新回到站位点。
bool plan_moves_player(const Json& plan) {
    const auto actions = plan.find("actions");
    if (actions == plan.end() || !actions->is_array()) return false;
    for (const auto& action : *actions) {
        if (!action.is_object() || action.value("type",std::string{}) != "key") continue;
        const auto key = action.value("key",std::string{});
        if (key == "W" || key == "A" || key == "S" || key == "D" || key == "SPACE") return true;
    }
    return false;
}
Json read_document(const std::filesystem::path& path, std::size_t limit) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("无法打开所选文档");
    std::string text(limit + 1, '\0');
    file.read(text.data(), static_cast<std::streamsize>(text.size()));
    text.resize(static_cast<std::size_t>(file.gcount()));
    if (text.starts_with("\xef\xbb\xbf")) text.erase(0, 3);
    return parse_document(text, limit);
}
void write_document(const std::filesystem::path& path, const Json& value) {
    auto temporary = path;
    temporary += ".partial";
    std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
    if (!file || !(file << value.dump(2) << '\n')) throw std::runtime_error("结果写入失败");
    file.close();
    if (!file) throw std::runtime_error("结果关闭失败");
    std::filesystem::rename(temporary, path);
}
std::filesystem::path new_directory(const std::string& root) {
    if (root.empty()) throw std::runtime_error("结果目录不能为空");
    const auto base = std::filesystem::absolute(std::filesystem::u8path(root));
    std::filesystem::create_directories(base);
    for (int retry = 0; retry < 8; ++retry) {
        const auto stamp = std::chrono::system_clock::now().time_since_epoch().count();
        auto path = base / ("debug-" + std::to_string(stamp) + "-" + std::to_string(++next_id));
        if (std::filesystem::create_directory(path)) return path;
    }
    throw std::runtime_error("不能建立独立结果目录");
}
bool timeline_mode(Mode mode) { return mode == Mode::MOVEMENT_TEST || mode == Mode::GRENADE_TEST; }
const char* timeline_name(Mode mode) { return mode == Mode::GRENADE_TEST ? "道具" : "身法"; }
const char* timeline_report(Mode mode) { return mode == Mode::GRENADE_TEST ? "grenade-run-plan.json" : mode == Mode::MOVEMENT_TEST ? "movement-run-plan.json" : "plan.json"; }
void publish_loaded_plan(Snapshot& s, Mode mode, const Json& plan) {
    auto& loaded = mode == Mode::GRENADE_TEST ? s.grenade_loaded_draft : s.movement_loaded_draft;
    auto& revision = mode == Mode::GRENADE_TEST ? s.grenade_loaded_revision : s.movement_loaded_revision;
    loaded = plan; ++revision;
}
std::string timeline_library_root(const Request& request) {
    return request.mode == Mode::GRENADE_TEST && request.movement_library_root == "cache/movement/plans"
        ? "cache/grenade/plans" : request.movement_library_root;
}
Json request_plan(const Request& request) {
    if (timeline_mode(request.mode)) {
        movement::timeline::Plan plan;
        std::string error;
        if (!movement::timeline::parse_plan(parse_document(request.plan_text,16*1024*1024),plan,error))
            throw std::runtime_error(error);
        return movement::timeline::plan_json(plan);
    }
    if (request.mode == Mode::FIRE_TEST)
        return make_fire_test_plan({{"shot_hold_ms",request.shot_hold_ms},{"fire_interval_ms",request.fire_interval_ms}});
    if (!request.plan_text.empty()) return validate_debug_plan(parse_document(request.plan_text));
    if (request.mode != Mode::COUNTERPULSE) return Json::object();
    return validate_debug_plan({{"schema_version",2},{"baseline","counter"},{"capture_enabled",false},
        {"shots",20},{"fire_delay_ms",0},{"fire_interval_ms",300},{"move_during_fire_delay",false},
        {"overlap_fire_interval",true},{"move_ms",500},{"counter_hold_ms",40},{"counter_delay_ms",0},
        {"shot_after_release_ms",18},{"shot_hold_ms",5},{"late_tolerance_ms",5},{"direction",2}});
}
Json request_sampling(const Request& request) {
    if (timeline_mode(request.mode)) return Json::object();
    if (request.mode == Mode::FIRE_TEST) {
        SamplingSettings settings; settings.hud_enabled = false;
        return sampling_settings_json(settings); // 原地点射不以其他页面的模型草稿作为准入条件。
    }
    if ((request.mode == Mode::EVALUATE_MANUAL || request.mode == Mode::EVALUATE_COMMANDS) && !request.override_sampling)
        return Json::object();
    if (request.sampling_text.empty() && (request.mode == Mode::EVALUATE_MANUAL ||
        request.mode == Mode::EVALUATE_COMMANDS || request.mode == Mode::DERIVE_DEFAULTS || request.mode == Mode::DERIVE_PLAN))
        return Json::object(); // 未覆盖才沿用原始Run参数，不能用默认值冒充其实际参数。
    auto settings = request.sampling_text.empty() ? SamplingSettings{} : parse_sampling_settings(parse_document(request.sampling_text));
    settings.hud_enabled = request.mode != Mode::FIRE_TEST && request.show_hud;
    return sampling_settings_json(settings);
}
DebugRunMode run_mode(Mode mode) {
    switch (mode) {
    case Mode::MANUAL_RECORDING: return DebugRunMode::ManualRecording;
    case Mode::EVALUATE_MANUAL: return DebugRunMode::EvaluateManual;
    case Mode::EVALUATE_COMMANDS: return DebugRunMode::EvaluateCommands;
    case Mode::DERIVE_DEFAULTS: return DebugRunMode::DeriveDefaults;
    case Mode::DERIVE_PLAN: return DebugRunMode::DeriveManualPlan;
    default: return DebugRunMode::Counterpulse;
    }
}
bool recoil_mode(Mode mode) { return mode == Mode::RECOIL_TEST || mode == Mode::RECOIL_CALIBRATE || mode == Mode::RECOIL_CAPTURE; }
bool single_use_recoil_mode(Mode mode) { return mode == Mode::RECOIL_CALIBRATE || mode == Mode::RECOIL_CAPTURE; }
bool physical_mode(Mode mode) { return mode == Mode::COUNTERPULSE || mode == Mode::FIRE_TEST || timeline_mode(mode) || recoil_mode(mode); }
bool uses_device(Mode mode) { return physical_mode(mode) || mode == Mode::MANUAL_RECORDING; }
bool runtime_available(const Context& context, Mode mode) {
    return context.runtime_idle || (mode == Mode::GRENADE_TEST && context.runtime);
}
std::shared_ptr<RuntimeGrenadeControl> borrow_grenade_control(const Context& context, std::atomic_bool& canceled) {
    if (!context.runtime) return {};
    std::string reason;
    auto control = context.runtime->acquire_grenade_control(canceled,reason);
    if (!control) throw DebugRunFailure(reason.empty()?"Runtime道具控制暂不可用":reason,true);
    return control;
}
grenade_alignment::SharedStream shared_stream(const std::shared_ptr<RuntimeGrenadeControl>& control) {
    if (!control) return {};
    return {[control](CapturedFrame& frame){return control->grab(frame);},
            [control]{return control->source_snapshot();}};
}
void admit(const Context& context, Mode mode) {
    if (!uses_device(mode)) return;
    if (!runtime_available(context,mode) || !context.input_recording_idle || !context.cleanup_known)
        throw std::runtime_error("请先停止Runtime和记录，并确认设备清理完成");
    if (!context.device || !context.device->output_owner_exclusive() ||
        (context.device->status() != MouseStatus::READY && context.device->status() != MouseStatus::DISABLED))
        throw std::runtime_error("已有设备未就绪或未持有独占职责");
    if (context.config.mouse.backend != MouseBackend::KMBOX_NET)
        throw std::runtime_error("该测试仅支持已有KMBOX NET连接");
    if (context.device->left_button_faulted() ||
        (context.device->left_button_cleanup_required() && !(mode==Mode::GRENADE_TEST && context.runtime)))
        throw std::runtime_error("左键清理尚未确认，不能开始新任务");
}

bool same_spawn(const Context& context, std::uint64_t generation) {
    if (!generation) return true;
    const auto current = context.radar ? context.radar->confirmed_spawn() : std::nullopt;
    return current && current->generation == generation && current->map == context.map.map_name &&
        current->team == weapon::team_name(context.map.local_team);
}

namespace {

std::optional<std::pair<double, double>> extract_plan_station_point(const Json& plan) {
    if (!plan.is_object()) return std::nullopt;
    if (const auto anchor = plan.find("anchor"); anchor != plan.end() && anchor->is_object()) {
        if (const auto position = anchor->find("position"); position != anchor->end() &&
            position->is_array() && position->size() >= 2 && (*position)[0].is_number() &&
            (*position)[1].is_number()) {
            const double sx = (*position)[0].get<double>(), sy = (*position)[1].get<double>();
            if (std::isfinite(sx) && std::isfinite(sy)) return std::make_pair(sx, sy);
        }
    }
    if (const auto notes = plan.find("notes"); notes != plan.end() && notes->is_string()) {
        const auto& text = notes->get_ref<const std::string&>();
        const auto at = text.find("setpos");
        if (at != std::string::npos) {
            const char* cursor = text.c_str() + at + 6;
            char* end = nullptr;
            const double sx = std::strtod(cursor, &end);
            if (end != cursor && std::isfinite(sx)) {
                cursor = end;
                const double sy = std::strtod(cursor, &end);
                if (end != cursor && std::isfinite(sy)) return std::make_pair(sx, sy);
            }
        }
    }
    return std::nullopt;
}

double wrap_signed_deg_local(double deg) noexcept {
    while (deg > 180.0) deg -= 360.0;
    while (deg <= -180.0) deg += 360.0;
    return deg;
}

std::uint8_t wasd_mask_for_angle(double rel_deg, std::uint8_t prev_mask) noexcept {
    static constexpr std::uint8_t kMasks[8] = {1, 3, 2, 6, 4, 12, 8, 9};
    static constexpr double kCenters[8] = {0.0, 45.0, 90.0, 135.0, 180.0, -135.0, -90.0, -45.0};
    if (prev_mask != 0) {
        for (int i = 0; i < 8; ++i) {
            if (kMasks[i] == prev_mask) {
                if (std::abs(wrap_signed_deg_local(rel_deg - kCenters[i])) <= 28.5) return prev_mask;
                break;
            }
        }
    }
    int best = 0;
    double best_err = 360.0;
    for (int i = 0; i < 8; ++i) {
        const double err = std::abs(wrap_signed_deg_local(rel_deg - kCenters[i]));
        if (err < best_err) { best_err = err; best = i; }
    }
    return kMasks[best];
}

std::uint8_t opposite_wasd(std::uint8_t mask) noexcept {
    std::uint8_t out = 0;
    if (mask & 1u) out |= 4u;
    if (mask & 4u) out |= 1u;
    if (mask & 2u) out |= 8u;
    if (mask & 8u) out |= 2u;
    return out;
}

bool kb_ack(const KeyboardReceipt& r) noexcept {
    return r.disposition == KeyboardDisposition::ACKNOWLEDGED;
}

bool user_interrupt_pressed(IMouseController& device) noexcept {
    InputSnapshot input;
    if (!device.poll_input(input) || !input.state_valid) return false;
    // W/A/S/D, Space, LeftClick, End
    for (int vk : {0x57, 0x41, 0x53, 0x44, 0x20, 0x01, 0x23}) {
        if (input.virtual_keys[static_cast<std::size_t>(vk)]) return true;
    }
    return false;
}

bool sleep_check(int total_ms, const std::function<bool()>& permitted, IMouseController& device) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(0, total_ms));
    while (std::chrono::steady_clock::now() < end) {
        if (!permitted() || user_interrupt_pressed(device)) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
    return permitted() && !user_interrupt_pressed(device);
}

} // namespace

// 只有出生表和方案的静态身份相符才使用固定站位。普通站位支持方案A自动走位或沿用5u门禁。
GrenadeStationCheck check_grenade_station(const Context& context, const Json& plan) {
    GrenadeStationCheck out;
    if (!context.radar) return out;
    const auto map = plan.value("map", std::string{});
    const auto team = plan.value("team", std::string{});
    const auto name = plan.value("name", std::string{});
    const auto side = name.starts_with("CT") ? "CT" : "T";
    const auto local_team = weapon::team_name(context.map.local_team);

    if (const auto slot = radar::plan_spawn_slot(name, side)) {
        out.is_spawn_plan = true;
        if (const auto fixed = context.radar->confirmed_spawn()) {
            const auto offset = plan_station_distance(plan, fixed->x, fixed->y);
            const bool matched = map == fixed->map && side == fixed->team &&
                (team.empty() || team == fixed->team) && fixed->team == local_team &&
                slot == fixed->slot && offset && (*offset == 0 || *offset < fixed->binding_radius) &&
                fixed->generation != 0;
            if (matched) {
                out.spawn_generation = fixed->generation;
                return out;
            }
            if (context.config.grenade_alignment.relax_spawn_station_check &&
                (map.empty() || map == context.map.map_name) &&
                (team.empty() || team == local_team)) {
                LOG_WARN("debug_session",
                         "出生点道具雷达号位不符(方案slot={}, 雷达slot={})，已按容错配置放行交由视觉精对核验",
                         slot, fixed->slot);
                return out;
            }
            throw std::runtime_error("当前出生号位与方案不符，请重新选点");
        }
        if (context.radar->requires_spawn_confirmation()) {
            if (context.config.grenade_alignment.relax_spawn_station_check &&
                (map.empty() || map == context.map.map_name) &&
                (team.empty() || team == local_team)) {
                LOG_WARN("debug_session",
                         "出生点道具雷达号位未确认(方案slot={})，已按容错配置放行交由视觉精对核验",
                         slot);
                return out;
            }
            throw std::runtime_error("本回合出生号位未确认或已离位，请重新选点");
        }
    }

    if (const auto position = context.radar->latest_position(); position && position->valid) {
        if (!map.empty() && position->map != map)
            throw std::runtime_error("当前位置与方案地图不一致，请确认已进入正确地图后再对齐");
        if (!team.empty() && !position->team.empty() && position->team != team)
            throw std::runtime_error("当前位置与方案阵营不一致，请确认当前阵营后再对齐");
        if (const auto target = extract_plan_station_point(plan)) {
            const double distance = std::hypot(target->first - position->world_x,
                                               target->second - position->world_y);
            out.target_x = target->first;
            out.target_y = target->second;
            out.initial_distance_u = distance;
            if (distance > 5.0) {
                const double walk_radius = std::clamp(
                    context.config.grenade_alignment.auto_walk_radius_units, 10.0, 220.0);
                // 方案A：仅非出生点道具在启用自动走位且距离在走位半径内时允许自动走位到位。
                if (!out.is_spawn_plan && context.config.grenade_alignment.auto_walk_enabled &&
                    distance <= walk_radius) {
                    out.needs_auto_walk = true;
                    return out;
                }
                if (!out.is_spawn_plan && context.config.grenade_alignment.auto_walk_enabled) {
                    throw std::runtime_error("当前距离方案站位 " +
                        std::to_string(static_cast<int>(std::lround(distance))) +
                        " 单位（超出自动走位范围 " +
                        std::to_string(static_cast<int>(std::lround(walk_radius))) +
                        "），请先靠近站位");
                }
                throw std::runtime_error("当前位置不在方案站位，请先按站位图站到方案站位后再对齐（当前偏差 " +
                    std::to_string(static_cast<int>(std::lround(distance))) + " 单位，容限 5）");
            }
        }
    }
    return out;
}

GrenadeAutoWalkOutcome run_grenade_auto_walk(
    const Context& context,
    double target_x,
    double target_y,
    double max_walk_radius_u,
    const std::function<bool()>& permitted,
    const std::function<void(const std::string&)>& on_status) {
    GrenadeAutoWalkOutcome out;
    if (!context.device || !context.radar) {
        out.message = "设备或雷达不可用，无法执行道具自动走位";
        return out;
    }
    auto& device = *context.device;
    bool keyboard_debt = false;
    bool active_shift = false;
    std::uint8_t active_mask = 0;

    const auto cleanup = [&]() noexcept -> bool {
        if (!keyboard_debt) return true;
        bool shift_ok = true;
        if (active_shift) {
            shift_ok = kb_ack(device.set_left_shift_key(false));
            if (shift_ok) active_shift = false;
        }
        active_mask = 0;
        const bool wasd_ok = kb_ack(device.cleanup_wasd_keyboard());
        const bool ok = wasd_ok && shift_ok;
        if (ok) keyboard_debt = false;
        return ok;
    };

    using Clock = std::chrono::steady_clock;
    constexpr double kArriveTol = 5.0;
    constexpr double kGlideStopDist = 11.0;
    constexpr double kGlideShiftDist = 28.0;
    constexpr int kBrakePulseMs = 55;
    constexpr int kGlitchGraceMs = 600;
    constexpr int kStuckMs = 2200;
    constexpr int kMaxWalkMs = 6000;
    const double abort_radius = std::clamp(max_walk_radius_u, 10.0, 220.0) + 20.0;

    auto cur_pos = context.radar->latest_position();
    if (!cur_pos || !cur_pos->valid) {
        out.message = "雷达位置无效，无法执行道具自动走位";
        return out;
    }
    double cur_dist = std::hypot(target_x - cur_pos->world_x, target_y - cur_pos->world_y);
    out.final_distance_u = cur_dist;
    if (cur_dist <= kArriveTol) {
        out.arrived = true;
        return out;
    }

    // 阶段 1：8 方向连续滑行 + Shift 减速 + 反向键急停刹车
    if (cur_dist > kGlideStopDist) {
        bool shift_engaged = false;
        double best_dist = cur_dist;
        double prev_dist = cur_dist;
        std::uint64_t prev_seq = cur_pos->frame_seq;
        auto prev_time = Clock::now();
        double closing_speed = 0.0;
        const auto glide_start = Clock::now();
        auto last_progress = glide_start;
        auto last_valid = glide_start;
        bool stuck = false;

        while (true) {
            if (!permitted() || user_interrupt_pressed(device)) {
                out.canceled = true;
                out.message = "人工操作取消道具自动走位";
                out.cleanup_known = cleanup();
                return out;
            }
            const auto now = Clock::now();
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - glide_start).count() >= kMaxWalkMs) {
                stuck = true;
                break;
            }
            const auto p = context.radar->latest_position();
            if (!p || !p->valid || p->age_ms > 1200) {
                if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_valid).count() > kGlitchGraceMs) {
                    out.message = "雷达位置持续无效，已停止道具自动走位";
                    out.cleanup_known = cleanup();
                    return out;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(12));
                continue;
            }
            last_valid = now;
            cur_pos = p;
            const double dx = target_x - p->world_x;
            const double dy = target_y - p->world_y;
            cur_dist = std::hypot(dx, dy);
            out.final_distance_u = cur_dist;

            if (cur_dist > abort_radius) {
                out.message = "超出自动走位范围，已停止";
                out.cleanup_known = cleanup();
                return out;
            }
            if (p->frame_seq == 0 || p->frame_seq != prev_seq) {
                const double dt_s = std::chrono::duration<double>(now - prev_time).count();
                if (dt_s > 0.015) {
                    closing_speed = std::clamp((prev_dist - cur_dist) / dt_s, 0.0, 280.0);
                }
                prev_dist = cur_dist;
                prev_seq = p->frame_seq;
                prev_time = now;
            }
            if (cur_dist <= best_dist - 3.0) {
                best_dist = cur_dist;
                last_progress = now;
            } else if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_progress).count() >= kStuckMs) {
                stuck = true;
                break;
            }

            const bool near_stop = cur_dist <= kGlideStopDist;
            const bool predictive_stop = cur_dist <= 22.0 && closing_speed > 40.0 &&
                (cur_dist - closing_speed * 0.085) <= 3.0;
            const bool passed_closest = cur_dist <= 20.0 && cur_dist > best_dist + 2.0;
            if (near_stop || predictive_stop || passed_closest) break;

            if (cur_dist <= kGlideShiftDist) shift_engaged = true;
            const double desired_yaw = std::atan2(dy, dx) * (180.0 / 3.14159265358979323846);
            const double rel = wrap_signed_deg_local(desired_yaw - p->yaw_game_deg);
            const std::uint8_t want_mask = wasd_mask_for_angle(rel, active_mask);

            keyboard_debt = true;
            if (shift_engaged != active_shift) {
                if (!kb_ack(device.set_left_shift_key(shift_engaged))) {
                    out.message = "Shift 键切换未确认，已停止走位";
                    out.cleanup_known = cleanup();
                    return out;
                }
                active_shift = shift_engaged;
            }
            if (want_mask != active_mask) {
                if (!kb_ack(device.set_wasd_keyboard(want_mask))) {
                    out.message = "WASD 方向键输出未确认，已停止走位";
                    out.cleanup_known = cleanup();
                    return out;
                }
                active_mask = want_mask;
                ++out.walk_steps;
            }
            if (on_status) {
                on_status("自动走位中（剩余 " + std::to_string(static_cast<int>(std::lround(cur_dist))) +
                          "u）；WASD/左键取消");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(12));
        }

        if (stuck) {
            out.message = "道具自动走位受阻，请避开障碍后重试";
            out.cleanup_known = cleanup();
            return out;
        }

        // 反向急停刹车
        if (active_shift) {
            if (!kb_ack(device.set_left_shift_key(false))) {
                out.message = "Shift 释放未确认";
                out.cleanup_known = cleanup();
                return out;
            }
            active_shift = false;
        }
        const std::uint8_t brake_mask = opposite_wasd(active_mask);
        if (brake_mask != 0) {
            if (kb_ack(device.set_wasd_keyboard(brake_mask))) {
                if (!sleep_check(kBrakePulseMs, permitted, device)) {
                    out.canceled = true;
                    out.message = "刹车期间已取消道具自动走位";
                    out.cleanup_known = cleanup();
                    return out;
                }
            }
        }
        if (!kb_ack(device.set_wasd_keyboard(0))) {
            out.message = "方向键释放未确认";
            out.cleanup_known = cleanup();
            return out;
        }
        active_mask = 0;
        if (!sleep_check(110, permitted, device)) {
            out.canceled = true;
            out.message = "停稳期间已取消道具自动走位";
            out.cleanup_known = cleanup();
            return out;
        }
    }

    // 阶段 2：近距 Shift 精密收口到 <= 5.0u（含贴墙/拐角停滞容错 <= 9.5u 交由视觉精对）
    const double phase2_start_dist = cur_dist;
    double prev_step_dist = cur_dist;
    int stall_steps = 0;
    for (int step = 0; step < 6; ++step) {
        if (!permitted() || user_interrupt_pressed(device)) {
            out.canceled = true;
            out.message = "微调期间已取消道具自动走位";
            out.cleanup_known = cleanup();
            return out;
        }
        auto p = context.radar->latest_position();
        if (!p || !p->valid) {
            const auto glitch_start = Clock::now();
            while (!p || !p->valid) {
                if (!permitted() || user_interrupt_pressed(device)) {
                    out.canceled = true;
                    out.message = "微调期间已取消道具自动走位";
                    out.cleanup_known = cleanup();
                    return out;
                }
                if (std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - glitch_start).count() > kGlitchGraceMs) {
                    out.message = "精修期间雷达位置持续无效，已停止走位";
                    out.cleanup_known = cleanup();
                    return out;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                p = context.radar->latest_position();
            }
        }
        const double dx = target_x - p->world_x;
        const double dy = target_y - p->world_y;
        cur_dist = std::hypot(dx, dy);
        out.final_distance_u = cur_dist;
        if (cur_dist <= kArriveTol) {
            out.arrived = true;
            out.cleanup_known = cleanup();
            return out;
        }
        if (cur_dist > abort_radius) {
            out.message = "超出自动走位范围，已停止";
            out.cleanup_known = cleanup();
            return out;
        }
        const double desired_yaw = std::atan2(dy, dx) * (180.0 / 3.14159265358979323846);
        const double rel = wrap_signed_deg_local(desired_yaw - p->yaw_game_deg);
        const std::uint8_t mask = wasd_mask_for_angle(rel, 0);
        // Shift 慢走约 130 u/s，计算脉冲时长并钳位在 [28, 140] ms
        const int hold_ms = std::clamp(static_cast<int>(std::lround((cur_dist / 130.0) * 1000.0)), 28, 140);
        keyboard_debt = true;
        if (!kb_ack(device.set_left_shift_key(true))) {
            out.message = "精修 Shift 按下未确认";
            out.cleanup_known = cleanup();
            return out;
        }
        active_shift = true;
        if (!kb_ack(device.set_wasd_keyboard(mask))) {
            out.message = "精修方向键输出未确认";
            out.cleanup_known = cleanup();
            return out;
        }
        active_mask = mask;
        ++out.walk_steps;
        if (!sleep_check(hold_ms, permitted, device)) {
            out.canceled = true;
            out.message = "精修期间已取消道具自动走位";
            out.cleanup_known = cleanup();
            return out;
        }
        if (!kb_ack(device.set_wasd_keyboard(0))) {
            out.message = "精修方向键释放未确认";
            out.cleanup_known = cleanup();
            return out;
        }
        active_mask = 0;
        if (!kb_ack(device.set_left_shift_key(false))) {
            out.message = "精修 Shift 释放未确认";
            out.cleanup_known = cleanup();
            return out;
        }
        active_shift = false;
        if (!sleep_check(95, permitted, device)) {
            out.canceled = true;
            out.message = "精修停稳期间已取消道具自动走位";
            out.cleanup_known = cleanup();
            return out;
        }
        if (const auto after = context.radar->latest_position(); after && after->valid) {
            const double after_dist = std::hypot(target_x - after->world_x, target_y - after->world_y);
            out.final_distance_u = after_dist;
            if (after_dist <= kArriveTol) {
                out.arrived = true;
                out.cleanup_known = cleanup();
                return out;
            }
            if (after_dist <= 9.5 && (prev_step_dist - after_dist) < 1.0) {
                if (++stall_steps >= 2) {
                    LOG_INFO("debug_session", "道具自动走位贴墙收敛容错放行 dist={:.1f}u", after_dist);
                    out.arrived = true;
                    out.cleanup_known = cleanup();
                    return out;
                }
            } else {
                stall_steps = 0;
            }
            prev_step_dist = after_dist;
        }
    }

    if (const auto p = context.radar->latest_position(); p && p->valid) {
        cur_dist = std::hypot(target_x - p->world_x, target_y - p->world_y);
        out.final_distance_u = cur_dist;
        if (cur_dist <= kArriveTol + 0.5) {
            out.arrived = true;
            out.cleanup_known = cleanup();
            return out;
        }
        if (cur_dist <= 9.5 && (phase2_start_dist - cur_dist) < 2.0) {
            LOG_INFO("debug_session", "道具自动走位贴墙收敛容错放行 dist={:.1f}u", cur_dist);
            out.arrived = true;
            out.cleanup_known = cleanup();
            return out;
        }
    }
    out.cleanup_known = cleanup();
    out.message = "自动走位未收敛到 5u 容限内（剩余 " +
        std::to_string(static_cast<int>(std::lround(out.final_distance_u))) + "u），请手动微调";
    return out;
}

} // namespace detail

std::optional<double> plan_station_distance(const Json& plan, double x, double y) {
    if (!std::isfinite(x) || !std::isfinite(y)) return std::nullopt;
    const auto pt = detail::extract_plan_station_point(plan);
    if (!pt) return std::nullopt;
    return std::hypot(pt->first - x, pt->second - y);
}

const char* state_name(State state) noexcept {
    switch (state) {
    case State::IDLE:return "空闲"; case State::WORKING:return "后台处理中";
    case State::PREPARED:return "已准备，未启动"; case State::RUNNING:return "执行中";
    case State::STOPPING:return "停止与清理中"; case State::COMPLETED:return "已完成";
    case State::CANCELED:return "已取消"; case State::FAILED:return "失败";
    case State::CLEANUP_UNKNOWN:return "清理未确认";
    } return "未知";
}
const char* physical_confirmation() noexcept { return "AUTO_STOP_COUNTERPULSE"; }
}
