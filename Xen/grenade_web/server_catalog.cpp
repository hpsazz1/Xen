#include "grenade_web/server_internal.h"
#include "movement/timeline.h"
#include "grenade_alignment/grenade_alignment.h"
#include "log/log.h"

#include <opencv2/imgcodecs.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <limits>
#include <set>
#include <sstream>

namespace grenade_web::detail {

namespace {
void write_json_atomic(const std::filesystem::path& target, const std::string& payload, const char* label) {
    auto tmp_path = target;
    tmp_path += ".tmp";
    {
        std::ofstream output(tmp_path, std::ios::binary | std::ios::trunc);
        if (!output) throw std::runtime_error(std::string(label) + "不可写");
        output << payload;
        output.flush();
        if (!output) throw std::runtime_error(std::string(label) + "写入失败");
    }
#ifdef _WIN32
    if (!MoveFileExW(tmp_path.c_str(), target.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        std::error_code ec;
        std::filesystem::remove(tmp_path, ec);
        throw std::runtime_error(std::string(label) + "原子替换失败");
    }
#else
    std::error_code ec;
    std::filesystem::rename(tmp_path, target, ec);
    if (ec) {
        std::filesystem::remove(tmp_path, ec);
        throw std::runtime_error(std::string(label) + "原子替换失败");
    }
#endif
}
} // namespace

std::vector<std::string> local_urls(const Config& config, std::uint16_t port) {
    const auto url = [port](const std::string& address) { return "http://" + address + ":" + std::to_string(port) + "/"; };
    if (config.bind_address != "0.0.0.0") return {url(config.bind_address)};
    std::vector<std::pair<bool,std::string>> candidates;
    ULONG size = 16384;
    std::vector<unsigned char> bytes(size);
    auto* adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(bytes.data());
    auto status = GetAdaptersAddresses(AF_INET,GAA_FLAG_INCLUDE_GATEWAYS,nullptr,adapters,&size);
    if (status == ERROR_BUFFER_OVERFLOW) {
        bytes.resize(size); adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(bytes.data());
        status = GetAdaptersAddresses(AF_INET,GAA_FLAG_INCLUDE_GATEWAYS,nullptr,adapters,&size);
    }
    if (status == NO_ERROR) for (auto* item = adapters; item; item = item->Next) {
        if (item->OperStatus != IfOperStatusUp || item->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        bool gateway = false;
        for (auto* entry=item->FirstGatewayAddress;entry;entry=entry->Next)
            if (entry->Address.lpSockaddr && entry->Address.lpSockaddr->sa_family==AF_INET &&
                reinterpret_cast<const sockaddr_in*>(entry->Address.lpSockaddr)->sin_addr.s_addr != INADDR_ANY) gateway=true;
        for (auto* entry=item->FirstUnicastAddress;entry;entry=entry->Next) {
            if (!entry->Address.lpSockaddr || entry->Address.lpSockaddr->sa_family != AF_INET) continue;
            const auto* address=reinterpret_cast<const sockaddr_in*>(entry->Address.lpSockaddr);
            char text[INET_ADDRSTRLEN]{};
            if (private_address(address->sin_addr.s_addr) && inet_ntop(AF_INET,&address->sin_addr,text,sizeof(text)))
                candidates.emplace_back(!gateway,url(text));
        }
    }
    std::sort(candidates.begin(),candidates.end());
    std::vector<std::string> result;
    for (const auto& [unused,address] : candidates)
        if (std::find(result.begin(),result.end(),address)==result.end()) result.push_back(address);
    result.push_back(url("127.0.0.1"));
    return result;
}

std::string sha256(std::string_view bytes) {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithm,BCRYPT_SHA256_ALGORITHM,nullptr,0) < 0)
        throw std::runtime_error("方案摘要初始化失败");
    struct Close { BCRYPT_ALG_HANDLE value; ~Close() { BCryptCloseAlgorithmProvider(value,0); } } close{algorithm};
    std::array<unsigned char,32> digest{};
    if (BCryptHash(algorithm,nullptr,0,reinterpret_cast<PUCHAR>(const_cast<char*>(bytes.data())),
                   static_cast<ULONG>(bytes.size()),digest.data(),static_cast<ULONG>(digest.size())) < 0)
        throw std::runtime_error("方案摘要计算失败");
    std::string result;
    for (const auto byte : digest) { result += "0123456789abcdef"[byte >> 4]; result += "0123456789abcdef"[byte & 15]; }
    return result;
}

std::string read_resource(const std::filesystem::path& path, std::size_t maximum, Clock::time_point deadline) {
    const auto size = std::filesystem::file_size(path);
    if (!size || size > maximum) throw std::runtime_error("参考资源为空或过大");
    std::ifstream file(path,std::ios::binary);
    std::string bytes;
    while (file && bytes.size() < size) {
        if (Clock::now() >= deadline) throw std::runtime_error("读取参考资源超时");
        char buffer[16384]; file.read(buffer,std::min<std::size_t>(sizeof(buffer),size-bytes.size()));
        bytes.append(buffer,static_cast<std::size_t>(file.gcount()));
    }
    if (bytes.size() != size || file.bad()) throw std::runtime_error("参考资源读取失败");
    return bytes;
}

} // namespace grenade_web::detail

namespace {

using namespace grenade_web::detail;

// 复用正式 Plan 解析；库文件格式/重复字段/注释规则与正式库保持一致。
// 网页额外限制总扫描量，并在分块读取及 JSON 事件间协作停止。
template<class Check>
movement::timeline::Plan read_catalog_plan(const std::filesystem::path& path, std::size_t& total, Check&& check) {
    check();
    const auto declared = std::filesystem::file_size(path);
    if (declared > kMaximumPlanBytes) throw CatalogLimit("单个道具方案超过16MiB");
    if (declared > kMaximumCatalogBytes - total) throw CatalogLimit("道具清单累计输入超过32MiB");
    std::ifstream file(path,std::ios::binary);
    if (!file) throw std::runtime_error("无法读取道具方案");
    std::string text;
    while (file) {
        check();
        char bytes[16 * 1024];
        const auto limit = std::min({sizeof(bytes),kMaximumPlanBytes - text.size() + 1,kMaximumCatalogBytes - total + 1});
        file.read(bytes,static_cast<std::streamsize>(limit));
        const auto count = static_cast<std::size_t>(file.gcount());
        if (count > kMaximumPlanBytes - text.size()) throw CatalogLimit("单个道具方案超过16MiB");
        if (count > kMaximumCatalogBytes - total) throw CatalogLimit("道具清单累计输入超过32MiB");
        total += count; text.append(bytes,count);
        check();
    }
    if (file.bad()) throw std::runtime_error("道具方案读取失败");
    std::vector<std::set<std::string>> keys;
    const auto document = Json::parse(text,[&](int depth, Json::parse_event_t event, Json& value) {
        check();
        if (depth > 32) throw std::runtime_error("方案嵌套过深");
        if (event == Json::parse_event_t::object_start) keys.emplace_back();
        if (event == Json::parse_event_t::key && !keys.back().insert(value.get<std::string>()).second)
            throw std::runtime_error("方案包含重复字段");
        if (event == Json::parse_event_t::object_end) keys.pop_back();
        return true;
    },true,true);
    check();
    movement::timeline::Plan plan;
    std::string error;
    const bool valid = movement::timeline::parse_plan(document,plan,error);
    check();
    if (!valid) throw std::runtime_error(error);
    return plan;
}

} // namespace

namespace grenade_web {

std::string Server::Impl::selection_json() {
    update_context();
    std::lock_guard lock(mutex);
    const bool active_request = selection_request && selection_request->generation == selection_context;
    const std::string& shown_state = active_request
        ? selection_state
        : (selection_state == "failed" ? selection_state : "idle");
    const std::string& shown_reason = active_request
        ? selection_reason
        : (selection_state == "failed" ? selection_reason : std::string{});
    Json result{{"state",shown_state},
        {"reason",shown_reason},
        {"request_id",active_request ? std::to_string(selection_request->id) : ""},
        {"plan_id",active_request ? selection_request->plan_id : ""},
        {"generation",selection_context},
        {"actual_plan_id",""},{"guidance",{{"state","hidden"},{"plan_id",""},{"message",""}}}};
    const auto& selected = capture_selection;
    if (!color_changed.load() && selected && current.valid && Clock::now() < capture_received + kCaptureHeartbeat &&
        selected->movement_test_enabled && selected->movement_test_mode == debug_session::Mode::GRENADE_TEST &&
        selected->grenade_current.is_object() && selected->grenade_current.contains("map") &&
        selected->grenade_current.at("map").is_string() &&
        selected->grenade_current.at("map").get_ref<const std::string&>() == current.map_name) {
        const auto id = std::filesystem::u8path(selected->grenade_selected_path).filename().u8string();
        result["actual_plan_id"] = std::string(id.begin(),id.end());
        result["guidance"] = {{"state",selected->grenade_guidance_state},
            {"plan_id",selected->grenade_guidance_plan_id},{"message",selected->grenade_guidance_message}};
    }
    return result.dump();
}

std::filesystem::path Server::Impl::marks_path() const {
    if (config.plans_root.empty()) throw std::runtime_error("缺少正式方案库路径");
    return std::filesystem::u8path(config.plans_root).parent_path() / "review-marks.json";
}

Server::Impl::Json Server::Impl::read_marks() {
    Json document{{"schema_version",1},{"marks",Json::object()}};
    const auto path = marks_path();
    // 文件尚未创建是首次标记的正常状态；存在性失败交给上层转成503。
    if (!std::filesystem::exists(path)) return document;
    std::error_code error;
    if (std::filesystem::file_size(path,error) > 2 * 1024 * 1024 || error)
        throw std::runtime_error("复核标记文件过大或不可读");
    std::ifstream input(path,std::ios::binary);
    if (!input) throw std::runtime_error("复核标记文件不可读");
    input >> document;
    if (!document.is_object() || !document.contains("marks") || !document["marks"].is_object())
        throw std::runtime_error("复核标记文件格式无效");
    return document;
}

std::string Server::Impl::marks_json() {
    std::lock_guard lock(marks_mutex);
    return read_marks().dump();
}

std::string Server::Impl::set_mark(const Json& body) {
    if (!body.is_object() || !body.contains("plan_id") || !body["plan_id"].is_string() ||
        !body.contains("mark") || !body["mark"].is_string())
        throw std::runtime_error("复核标记请求缺少方案ID或标记");
    const auto plan_id = body["plan_id"].get<std::string>();
    const auto mark = body["mark"].get<std::string>();
    if (plan_id.empty() || plan_id.size() > 200 || plan_id.find_first_of("/\\:") != std::string::npos ||
        plan_id.find("..") != std::string::npos)
        throw std::runtime_error("复核标记方案ID无效");
    if (!mark.empty() && mark != "keep" && mark != "remove" && mark != "inaccurate")
        throw std::runtime_error("复核标记选项无效");
    const auto text = [&](const char* key,std::size_t limit) {
        if (!body.contains(key)) return std::string{};
        if (!body[key].is_string()) throw std::runtime_error("复核标记元数据格式无效");
        const auto value = body[key].get<std::string>();
        if (value.size() > limit) throw std::runtime_error("复核标记元数据过长");
        return value;
    };
    const auto name = text("name",200), name_zh = text("name_zh",200);
    const auto raw_map = text("map",64);
    const auto map = raw_map.empty() ? std::string{} : radar::normalize_map_name(raw_map);
    const auto team = text("team",8);
    std::lock_guard lock(marks_mutex);
    auto document = read_marks();
    const auto now = utc_timestamp();
    document["schema_version"] = 1;
    document["updated_at"] = now;
    if (mark.empty()) document["marks"].erase(plan_id);
    else document["marks"][plan_id] = {{"mark",mark},{"updated_at",now},
        {"name",name},{"name_zh",name_zh},{"map",map},{"team",team}};
    write_json_atomic(marks_path(), document.dump(2) + '\n', "复核标记文件");
    return document.dump();
}

std::filesystem::path Server::Impl::name_fixes_path() const {
    if (config.plans_root.empty()) throw std::runtime_error("缺少正式方案库路径");
    return std::filesystem::u8path(config.plans_root).parent_path() / "name-corrections.json";
}

Server::Impl::Json Server::Impl::read_name_fixes() {
    Json document{{"schema_version",1},{"corrections",Json::object()}};
    const auto path = name_fixes_path();
    if (!std::filesystem::exists(path)) return document;
    std::error_code error;
    if (std::filesystem::file_size(path,error) > 2 * 1024 * 1024 || error)
        throw std::runtime_error("中文名纠错文件过大或不可读");
    std::ifstream input(path,std::ios::binary);
    if (!input) throw std::runtime_error("中文名纠错文件不可读");
    input >> document;
    if (!document.is_object() || !document.contains("corrections") || !document["corrections"].is_object())
        throw std::runtime_error("中文名纠错文件格式无效");
    return document;
}

std::string Server::Impl::name_fixes_json() {
    std::lock_guard lock(marks_mutex);
    return read_name_fixes().dump();
}

std::string Server::Impl::set_name_fix(const Json& body) {
    if (!body.is_object()) throw std::runtime_error("中文名纠错请求格式无效");
    const auto text = [&](const char* key,std::size_t limit,bool required) {
        if (!body.contains(key) || !body[key].is_string())
            throw std::runtime_error("中文名纠错请求字段不完整");
        const auto value = body[key].get<std::string>();
        if (value.size() > limit || (required && value.empty()) ||
            value.find_first_of("\r\n\t") != std::string::npos)
            throw std::runtime_error("中文名纠错字段无效");
        return value;
    };
    const auto map = radar::normalize_map_name(text("map",64,true)), team = text("team",8,true);
    const auto mode = text("mode",16,true), group_key = text("group_key",200,true);
    const auto label = text("label",120,false);
    if (team != "T" && team != "CT") throw std::runtime_error("中文名纠错阵营无效");
    if (mode != "station" && mode != "target") throw std::runtime_error("中文名纠错模式无效");
    const auto key = map + "\x1f" + team + "\x1f" + mode + "\x1f" + group_key;
    std::lock_guard lock(marks_mutex);
    auto document = read_name_fixes();
    if (label.empty()) document["corrections"].erase(key);
    else document["corrections"][key] = {{"map",map},{"team",team},{"mode",mode},
        {"group_key",group_key},{"label",label},{"updated_at",utc_timestamp()}};
    document["schema_version"] = 1;
    document["updated_at"] = utc_timestamp();
    write_json_atomic(name_fixes_path(), document.dump(2) + '\n', "中文名纠错文件");
    return document.dump();
}

// 页面可能在离位、死亡或换回合后才发送上一轮的 HUD。只展示服务仍持有的同代确认。
void Server::Impl::check_hud_spawn_locked(const std::optional<radar::ConfirmedSpawn>& spawn) {
    const auto fixed = auto_hud.value("confirmed_spawn",std::string{});
    if (!radar || fixed.empty()) return;
    if (spawn && spawn->generation == hud_spawn_generation &&
        spawn->team + std::to_string(spawn->slot) == fixed) return;
    clear_auto_hud_locked();
}

void Server::Impl::clear_auto_hud_locked() {
    auto_hud = Json{{"schema_version",1},{"matched",false},{"auto_selected",false},
        {"auto_recommended",false},{"spawn",false},{"confirmed_spawn",""},
        {"position_matched",false},{"position_pending",false},{"position_distance",0.0},
        {"plan_id",""},{"selected",false},{"reason","出生号位尚未确认或已失效"}};
    hud_spawn_generation = 0;
}

std::string Server::Impl::auto_hud_json() {
    const auto spawn = radar ? radar->confirmed_spawn() : std::nullopt;
    std::lock_guard lock(auto_hud_mutex);
    check_hud_spawn_locked(spawn);
    return auto_hud.dump();
}

std::string Server::Impl::set_auto_hud(const Json& body) {
    if (!body.is_object()) throw std::runtime_error("自动点位 HUD 请求格式无效");
    const auto text = [&](const char* key,std::size_t limit) {
        if (!body.contains(key)) return std::string{};
        if (!body[key].is_string()) throw std::runtime_error("自动点位 HUD 字段类型无效");
        const auto value = body[key].get<std::string>();
        if (value.size() > limit || value.find_first_of("\r\n\t") != std::string::npos)
            throw std::runtime_error("自动点位 HUD 字段非法");
        return value;
    };
    const bool auto_recommendation = body.value("auto_recommended", body.value("auto_selected", false));
    const int station_plan_index = std::clamp(body.value("station_plan_index", 0), 0, 99);
    const int station_plan_count = std::clamp(body.value("station_plan_count", 0), 0, 99);
    // HUD 只描述页面状态。找点和投掷独立读取服务确认，不信任客户端字段。
    const auto fixed = text("confirmed_spawn",4);
    if (!fixed.empty() && (!body.value("spawn",false) ||
        !radar::plan_spawn_slot(fixed,spawn_team(fixed,{}))))
        throw std::runtime_error("出生号位无效");
    Json document{{"schema_version",1},
        {"matched",body.value("matched",false)},
        {"auto_selected",auto_recommendation},
        {"auto_recommended",auto_recommendation},
        {"spawn",body.value("spawn",false)},
        {"station_plan_index",station_plan_index},
        {"station_plan_count",station_plan_count},
        {"confirmed_spawn",fixed},
        {"position_pending",fixed.empty() && body.value("position_pending",false)},
        {"position_matched",!fixed.empty() || (body.value("position_matched",false) && !body.value("position_pending",false))},
        {"position_distance",fixed.empty() ? Json(body.value("position_distance",0.0)) : Json(nullptr)},
        {"selected",body.value("selected",false)},
        {"station",text("station",200)},
        {"coordinate",text("coordinate",120)},
        {"held",text("held",80)},
        {"target_item",text("target_item",80)},
        {"plan",text("plan",300)},
        {"plan_id",text("plan_id",160)},
        {"reason",text("reason",120)},
        {"updated_at",utc_timestamp()}};
    const auto spawn = radar && !fixed.empty() ? radar->confirmed_spawn() : std::nullopt;
    const auto generation_text = text("spawn_generation",20);
    std::scoped_lock lock(mutex,auto_hud_mutex);
    if (radar && (!body.contains("generation") || body["generation"]!=selection_context))
        throw std::runtime_error("当前雷达状态已更新，忽略旧推荐");
    auto_hud = std::move(document);
    hud_spawn_generation = spawn && generation_text == std::to_string(spawn->generation)
        ? spawn->generation : 0;
    check_hud_spawn_locked(spawn);
    return auto_hud.dump();
}

std::filesystem::path Server::Impl::catalog_path(const std::string& id, Clock::time_point deadline) {
    std::string catalog_snapshot;
    if (id.empty() || !refresh_catalog(deadline, &catalog_snapshot)) throw std::runtime_error("道具清单暂不可用");
    const auto cur = update_context();
    const auto entries = Json::parse(catalog_snapshot);
    if (!cur.valid || std::none_of(entries.begin(),entries.end(),[&](const auto& item) {
        return item["id"] == id && item["map"] == cur.map_name && item["team"] == weapon::team_name(cur.local_team);
    })) throw std::runtime_error("当前地图与阵营中没有此方案");
    const auto root = std::filesystem::canonical(std::filesystem::u8path(config.plans_root));
    const auto path = std::filesystem::canonical(root / std::filesystem::u8path(id));
    if (path.parent_path() != root || path.extension() != ".json") throw std::runtime_error("方案文件位置无效");
    return path;
}

std::pair<std::string,std::string> Server::Impl::reference_resource(
        const std::string& id, const std::string& kind,
        Clock::time_point deadline, const std::string& expected_revision) {
    const auto path = catalog_path(id,deadline);
    const auto root = std::filesystem::canonical(path.parent_path().parent_path() / "references");
    const auto directory = std::filesystem::canonical(root / path.stem());
    if (directory.parent_path() != root) throw std::runtime_error("参考资源位置无效");
    std::string identity = id;
    for (const auto& file : {path,directory/"reference.json",directory/"standing.png",directory/"aim.png"}) {
        if (!std::filesystem::exists(file)) { identity += ":missing"; continue; }
        identity += ":" + std::to_string(std::filesystem::last_write_time(file).time_since_epoch().count()) +
            ":" + std::to_string(std::filesystem::file_size(file));
    }
    if (kind == "aim-preview") {
        if (const auto preview = preview_cache.find(id);
            preview != preview_cache.end() && preview->second.identity == identity) {
            if (!expected_revision.empty() && preview->second.revision != expected_revision)
                throw std::runtime_error("参考图版本已更新，请重新读取标记");
            return {"image/jpeg",preview->second.bytes};
        }
    }
    const auto cached = reference_cache.find(id);
    if (kind == "manifest" && cached != reference_cache.end() && identity == cached->second.first)
        return {"application/json; charset=utf-8",cached->second.second};
    const auto manifest_bytes = read_resource(directory / "reference.json",1024*1024,deadline);
    const auto manifest = Json::parse(manifest_bytes);
    const auto plan = Json::parse(read_resource(path,1024*1024,deadline),nullptr,true,true);
    const auto reference = grenade_alignment::load_reference(path,plan,true);
    if (!expected_revision.empty() && reference.revision != expected_revision)
        throw std::runtime_error("参考图版本已更新，请重新读取标记");
    if (read_resource(directory / "reference.json",1024*1024,deadline) != manifest_bytes)
        throw std::runtime_error("参考资源已更新，请重试");
    const auto encode_aim_preview = [&]() -> std::string {
        if (!manifest.contains("aim_image") || reference.aim_image.empty())
            throw std::runtime_error("瞄点图尚未采集");
        const auto& geometry = reference.geometry;
        const double crop_width = std::min<double>(
            geometry.source_width, geometry.roi_width * geometry.scale_x * 2.0);
        const double crop_height = std::min<double>(
            geometry.source_height, geometry.roi_height * geometry.scale_y * 2.0);
        const double center_x = geometry.roi_x + geometry.roi_width * geometry.scale_x / 2.0;
        const double center_y = geometry.roi_y + geometry.roi_height * geometry.scale_y / 2.0;
        const double left = std::clamp(center_x - crop_width / 2.0, 0.0,
            geometry.source_width - crop_width);
        const double top = std::clamp(center_y - crop_height / 2.0, 0.0,
            geometry.source_height - crop_height);
        const int width = std::clamp(static_cast<int>(std::lround(crop_width)), 1,
            reference.aim_image.cols);
        const int height = std::clamp(static_cast<int>(std::lround(crop_height)), 1,
            reference.aim_image.rows);
        const int x = std::clamp(static_cast<int>(std::lround(left)), 0,
            reference.aim_image.cols - width);
        const int y = std::clamp(static_cast<int>(std::lround(top)), 0,
            reference.aim_image.rows - height);
        std::vector<unsigned char> encoded;
        if (!cv::imencode(".jpg", reference.aim_image(cv::Rect(x,y,width,height)),
                encoded, {cv::IMWRITE_JPEG_QUALITY, 85}) || encoded.empty())
            throw std::runtime_error("瞄点预览编码失败");
        return std::string(encoded.begin(),encoded.end());
    };
    const auto remember_aim_preview = [&]() {
        if (!manifest.contains("aim_image") || reference.aim_image.empty()) return;
        if (preview_cache.size() >= 64 && !preview_cache.contains(id)) preview_cache.clear();
        preview_cache[id] = {identity,reference.revision,encode_aim_preview()};
    };
    if (kind == "manifest") {
        Json value{{"ready",!reference.aim_image.empty()},
            {"aim_ready",!reference.aim_image.empty()},{"standing_ready",!reference.standing_image.empty()},
            {"plan_id",id},{"revision",reference.revision},
            {"standing_width",reference.standing_image.cols},{"standing_height",reference.standing_image.rows},
            {"standing_note",manifest.value("standing_note",std::string{})}};
        const auto name = plan.value("name",std::string{});
        const auto team = spawn_team(name,plan.value("team",std::string{}));
        if (radar::plan_spawn_slot(name,team)>0) {
            value["spawn_map"] = radar::normalize_map_name(plan.value("map",std::string{}));
            value["spawn_team"] = team;
            value["shared_spawn"] = manifest.value("standing_source",std::string{})=="shared_spawn";
        }
        if (plan.contains("tactics") && plan["tactics"].is_string()) {
            const auto& tactics = plan["tactics"].get_ref<const std::string&>();
            if (!tactics.empty()) value["tactics"] = tactics;
        }
        for (const auto* field : {"name", "name_zh", "recommended_throw_time"}) {
            const auto it = plan.find(field);
            if (it != plan.end() && it->is_string() && !it->get_ref<const std::string&>().empty())
                value[field] = *it;
        }
        if (!reference.aim_image.empty()) {
            value["geometry"] = manifest.at("geometry");
            value["target_x"] = reference.target.x; value["target_y"] = reference.target.y;
        }
        if (manifest.contains("standing_marker")) value["standing_marker"] = manifest["standing_marker"];
        if (reference_cache.size() >= 32 && !reference_cache.contains(id)) reference_cache.clear();
        auto metadata=value.dump(); reference_cache[id]={identity,metadata};
        remember_aim_preview();
        return {"application/json; charset=utf-8",std::move(metadata)};
    }
    if (kind == "aim-preview") {
        if (!manifest.contains("aim_image") || reference.aim_image.empty())
            throw std::runtime_error("瞄点图尚未采集");
        remember_aim_preview();
        return {"image/jpeg",preview_cache.at(id).bytes};
    }
    if (!manifest.contains(kind + "_image")) throw std::runtime_error("该图片尚未采集");
    const auto image_path = std::filesystem::canonical(directory / (kind + ".png"));
    if (image_path.parent_path() != directory) throw std::runtime_error("参考图片位置无效");
    auto bytes = read_resource(image_path,64*1024*1024,deadline);
    if (sha256(bytes) != manifest.at("image_sha256").at(kind + "_image").get<std::string>())
        throw std::runtime_error("参考图片已更新，请重试");
    return {"image/png",std::move(bytes)};
}

std::pair<int,std::string> Server::Impl::select_plan(const std::string& body, Clock::time_point deadline) {
    update_context();
    const auto document = Json::parse(body,nullptr,false);
    const auto reject = [](const char* reason) {
        return std::pair{409,Json{{"state","failed"},{"reason",reason}}.dump()};
    };
    if (!document.is_object() || !document.contains("plan_id") || !document["plan_id"].is_string() ||
        !document.contains("generation") || !document["generation"].is_string())
        return reject("方案选择格式无效");
    const auto plan_id = document["plan_id"].get<std::string>();
    if (plan_id.empty() || plan_id.size() > 160 || plan_id.find_first_of("/\\:\0",0,4) != std::string::npos)
        return reject("方案标识无效");
    std::string catalog_snapshot;
    if (!refresh_catalog(deadline, &catalog_snapshot)) return reject("道具清单暂不可用");
    const auto cur = update_context();
    if (!cur.valid || cur.local_team == weapon::Team::UNKNOWN)
        return reject("地图或阵营已改变，请重新选择");
    const auto entries = Json::parse(catalog_snapshot);
    const auto found = std::find_if(entries.begin(),entries.end(),[&](const auto& item) {
        return item["id"] == plan_id && item["map"] == cur.map_name &&
            item["team"] == weapon::team_name(cur.local_team);
    });
    if (found == entries.end()) return reject("当前地图与阵营中没有此方案");
    const auto path = catalog_path(plan_id,deadline).u8string();
    std::lock_guard lock(mutex);
    if (selection_state == "pending") return reject("正在载入方案，请稍候");
    if (document["generation"]!=selection_context)
        return reject("地图、阵营或雷达颜色已改变，请重新选择");
    if (selection_sequence == std::numeric_limits<std::uint64_t>::max()) return reject("方案选择序号已耗尽");
    selection_request = SelectionRequest{++selection_sequence,cur.context_epoch,plan_id,
        std::string(path.begin(),path.end()),cur.map_name,weapon::team_name(cur.local_team),selection_context};
    selection_state = "pending"; selection_reason.clear(); selection_delivered = false;
    selection_deadline = Clock::now() + std::chrono::seconds(8);
    return {202,Json{{"state","pending"},{"request_id",std::to_string(selection_request->id)},
        {"plan_id",plan_id},{"generation",selection_context}}.dump()};
}

bool Server::Impl::plan_teleport_command(const std::filesystem::path& path, std::string& command) {
    try {
        std::ifstream file(path,std::ios::binary);
        if (!file) return false;
        Json document; file >> document;
        movement::timeline::Plan plan;
        std::string error;
        if (!movement::timeline::parse_plan(document,plan,error)) return false;
        const auto pose = parse_console_pose(plan.notes);
        if (!pose.has_position || !pose.has_angles) return false;
        std::ostringstream value;
        value << std::fixed << std::setprecision(3)
            << "setpos " << pose.x << ' ' << pose.y << ' ' << pose.z
            << "; setang " << pose.yaw << ' ' << pose.pitch << ' ' << pose.roll;
        command = value.str();
        return true;
    } catch (...) { return false; }
}

std::filesystem::path Server::Impl::plan_reference_path(const std::filesystem::path& plan_path) const {
    return plan_path.parent_path().parent_path() / "references" / plan_path.stem() / "reference.json";
}

bool Server::Impl::refresh_catalog(Clock::time_point request_deadline, std::string* catalog_out) {
    std::lock_guard cat_lock(catalog_mutex);
    if (Clock::now() < next_catalog) {
        if (!catalog.empty() && catalog_out) *catalog_out = catalog;
        return !catalog.empty();
    }
    next_catalog = Clock::now() + std::chrono::seconds(2);
    try {
        const auto deadline = std::min(request_deadline,Clock::now() + kCatalogTimeout);
        auto next_context = Clock::time_point{};
        const auto check = [&] {
            if (stopping) throw CatalogLimit("道具清单读取已取消");
            const auto now = Clock::now();
            if (now >= deadline) throw CatalogLimit("道具清单读取超过时间预算");
            if (now >= next_context) { update_context(); next_context = now + std::chrono::milliseconds(10); }
        };
        std::vector<std::pair<std::string,std::string>> entries;
        std::size_t visited = 0, total = 0, response_bytes = 2;
        const auto root = std::filesystem::u8path(config.plans_root);
        Json mark_document{{"marks",Json::object()}};
        { std::lock_guard lock(marks_mutex); mark_document = read_marks(); }
        const auto& mark_entries = mark_document["marks"];
        check();
        if (std::filesystem::exists(root)) for (const auto& entry : std::filesystem::directory_iterator(root)) {
            check();
            if (++visited > kMaximumCatalogEntries) throw CatalogLimit("道具目录条目超过8192项");
            // 与正式库相同：只读本层 .json，忽略临时文件、子目录和符号链接。
            if (entry.path().extension() != ".json") continue;
            try {
                if (entry.is_symlink() || !entry.is_regular_file()) continue;
                const auto plan = read_catalog_plan(entry.path(),total,check);
                const auto filename = entry.path().filename().u8string();
                const std::string id(filename.begin(),filename.end());
                const auto plan_map = plan.map.empty() ? std::string{} : radar::normalize_map_name(plan.map);
                Json entry_json{{"id",id},{"name",plan.name},{"map",plan_map},{"team",movement::timeline::plan_team(plan)}};
                if (!plan.tactics.empty()) entry_json["tactics"] = plan.tactics;
                for (const auto* field : {"name_zh", "sybz", "standing_image_file",
                        "standing_image_url", "usage_count_3m", "usage_rate_3m",
                        "usage_count_total", "recent_throws_30d", "recommended_throw_time",
                        "source_url", "verification", "details_complete"}) {
                    if (plan.by_map.contains(field)) entry_json[field] = plan.by_map.at(field);
                }
                if (mark_entries.contains(id) && mark_entries[id].is_object()) {
                    entry_json["mark"] = mark_entries[id].value("mark",std::string{});
                    entry_json["mark_updated_at"] = mark_entries[id].value("updated_at",std::string{});
                }
                if (const auto pose = parse_console_pose(plan.notes); pose.has_position || pose.has_angles) {
                    Json anchor = Json::object();
                    if (pose.has_position) anchor["position"] = {pose.x,pose.y,pose.z};
                    if (pose.has_angles) anchor["angles"] = {pose.yaw,pose.pitch,pose.roll};
                    anchor["valid"] = pose.has_position;
                    entry_json["anchor"] = std::move(anchor);
                }
                if (const auto slot = radar::plan_spawn_slot(plan.name,spawn_team(plan.name,plan.team)); slot > 0)
                    entry_json["spawn_slot"] = slot;
                auto encoded = entry_json.dump();
                check();
                response_bytes += encoded.size() + (entries.empty() ? 0 : 1);
                if (response_bytes > kMaximumResponse) throw CatalogLimit("网页道具清单超过响应上限");
                auto sort_key = plan.name;
                if (!plan.map.empty()) sort_key += " / " + plan.map;
                if (!plan.location.empty()) sort_key += " / " + plan.location;
                sort_key += " [方案库/" + id + "]";
                entries.emplace_back(std::move(sort_key),std::move(encoded));
            } catch (const CatalogLimit&) { throw; }
            catch (const std::exception&) { /* 单个坏文件不阻断正式方案列表。 */ }
        }
        check();
        std::sort(entries.begin(),entries.end(),[](const auto& a, const auto& b) { return a.first < b.first; });
        std::string encoded = "[";
        for (const auto& entry : entries) {
            check();
            if (encoded.size() > 1) encoded += ',';
            encoded += entry.second;
        }
        encoded += ']';
        check();
        catalog = std::move(encoded);
        if (catalog_out) *catalog_out = catalog;
        // 全量 by-map 采集期间大库基本静态；避免每次选择都重新解析约 3800 个文件，
        // 小库仍保留原有的 2 秒编辑可见性。
        next_catalog = Clock::now() +
            (entries.size() > 512 ? std::chrono::seconds(30) : std::chrono::seconds(2));
        std::lock_guard lock(mutex); state.error.clear();
        return true;
    } catch (const std::exception& error) {
        catalog.clear();
        if (catalog_out) catalog_out->clear();
        std::lock_guard lock(mutex); state.error = "道具清单读取失败：" + std::string(error.what());
        if (!stopping) LOG_WARN("grenade_web", "{}", state.error);
        return false;
    }
}

} // namespace grenade_web
