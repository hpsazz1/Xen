#include "debug_session/debug_session_internal.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <set>
#include <stdexcept>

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

// 只有出生表和方案的静态身份相符才使用固定站位。普通站位沿用实测路径。
std::uint64_t check_grenade_station(const Context& context, const Json& plan) {
    if (!context.radar) return 0;
    const auto map = plan.value("map",std::string{});
    const auto team = plan.value("team",std::string{});
    const auto name = plan.value("name",std::string{});
    const auto side = name.starts_with("CT") ? "CT" : "T";
    if (const auto slot = radar::plan_spawn_slot(name,side)) {
        if (const auto fixed = context.radar->confirmed_spawn()) {
            // 静态站位核对防止历史编号误配，与玩家当前坐标无关。
            const auto offset = plan_station_distance(plan,fixed->x,fixed->y);
            if (map!=fixed->map || side!=fixed->team || (!team.empty() && team!=fixed->team) ||
                fixed->team!=weapon::team_name(context.map.local_team) || slot!=fixed->slot ||
                !offset || (*offset!=0 && *offset>=fixed->binding_radius) || !fixed->generation)
                throw std::runtime_error("当前出生号位与方案不符，请重新选点");
            return fixed->generation;
        }
        if (context.radar->requires_spawn_confirmation())
            throw std::runtime_error("本回合出生号位未确认或已离位，请重新选点");
    }
    if (const auto position=context.radar->latest_position(); position && position->valid) {
        if (!map.empty() && position->map != map)
            throw std::runtime_error("当前位置与方案地图不一致，请确认已进入正确地图后再对齐");
        if (!team.empty() && !position->team.empty() && position->team != team)
            throw std::runtime_error("当前位置与方案阵营不一致，请确认当前阵营后再对齐");
        if (const auto distance=plan_station_distance(plan,position->world_x,position->world_y);
            distance && *distance > 5.0)
            throw std::runtime_error("当前位置不在方案站位，请先按站位图站到方案站位后再对齐（当前偏差 "+
                std::to_string(static_cast<int>(std::lround(*distance)))+" 单位，容限 5）");
    }
    return 0;
}

} // namespace detail

std::optional<double> plan_station_distance(const Json& plan, double x, double y) {
    if (!std::isfinite(x) || !std::isfinite(y) || !plan.is_object()) return std::nullopt;
    if (const auto anchor=plan.find("anchor"); anchor!=plan.end() && anchor->is_object()) {
        if (const auto position=anchor->find("position"); position!=anchor->end() &&
            position->is_array() && position->size()>=2 && (*position)[0].is_number() &&
            (*position)[1].is_number()) {
            const double sx=(*position)[0].get<double>(), sy=(*position)[1].get<double>();
            if (std::isfinite(sx) && std::isfinite(sy)) return std::hypot(sx-x,sy-y);
        }
    }
    if (const auto notes=plan.find("notes"); notes!=plan.end() && notes->is_string()) {
        const auto& text=notes->get_ref<const std::string&>();
        const auto at=text.find("setpos");
        if (at!=std::string::npos) {
            const char* cursor=text.c_str()+at+6;
            char* end=nullptr;
            const double sx=std::strtod(cursor,&end);
            if (end!=cursor && std::isfinite(sx)) {
                cursor=end;
                const double sy=std::strtod(cursor,&end);
                if (end!=cursor && std::isfinite(sy)) return std::hypot(sx-x,sy-y);
            }
        }
    }
    return std::nullopt;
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
