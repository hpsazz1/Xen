#include "grenade_web/server_internal.h"
#include "grenade_obs_page.h"
#include "movement/timeline.h"
#include "log/log.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>

namespace {
constexpr char kAutoHudPage[] = R"HTML(<!doctype html>
<html lang="zh-CN"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Xen 自动点位</title>
<style>
html,body{margin:0;width:100vw;height:100vh;overflow:hidden;background:#000;color:#fff;font:13px/1.35 "Microsoft YaHei UI","Segoe UI",sans-serif}
.hud{height:100%;box-sizing:border-box;padding:7px 12px;display:flex;flex-direction:column;justify-content:center;gap:3px}
.row{display:flex;align-items:baseline;gap:8px;min-width:0;white-space:nowrap;overflow:hidden}
.label{flex:none;color:#9fb4d0;font-size:11px}
.value{min-width:0;overflow:hidden;text-overflow:ellipsis;font-size:13px;font-weight:600}
.coord{margin-left:6px;flex:none;color:#c9d6e6;font-size:11px;font-weight:400}
.status{flex:none;color:#7fe3a3;font-size:11px;font-weight:600}
.hidden{display:none!important}
</style></head><body><div class="hud" id="hud"></div>
<script>
const side=new URLSearchParams(location.search).get('side')==='right'?'right':'left';
const esc=value=>String(value??'').replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));
const root=document.getElementById('hud');
function render(data){
  const d=data&&typeof data==='object'?data:{};
  const matched=d.matched===true;
  const held=esc(d.held||'');
  const plan=matched?esc(d.plan||''):'';
  const distance=Number(d.position_distance)||0;
  const positionMatched=d.position_matched===true&&!d.position_pending;
  const excess=Math.max(0,distance-5).toFixed(1);
  const description=d.confirmed_spawn?'出生点已确认 '+esc(d.confirmed_spawn):d.position_pending?'等待确认出生号位':`${positionMatched?'位置匹配':'位置不匹配'} ${distance.toFixed(1)}u · 还差 ${excess}u`;
  const position=matched?`<div class="row"><span class="status" style="color:${positionMatched?'#7fe3a3':'#ffb450'}">${description}</span></div>`:'';
  if(side==='left'){
    root.innerHTML=`<div class="row"><span class="label">自动瞄点</span><span class="value">${plan}</span></div>${position}
      <div class="row"><span class="label">手持道具</span><span class="value">${held}</span></div>`;
  }else{
    root.innerHTML=`<div class="row"><span class="label">自动瞄点</span><span class="value">${plan}</span></div>${position}`;
  }
}
async function poll(){
  try{
    const response=await fetch('/auto-hud.json',{cache:'no-store'});
    if(response.ok)render(await response.json());
  }catch{}
  setTimeout(poll,500);
}
render({});poll();
</script></body></html>)HTML";
} // namespace

namespace grenade_web::detail {

namespace {
std::atomic<std::uint64_t> service_sequence{0};
} // namespace

bool nonblocking(SOCKET socket) {
    u_long mode = 1;
    return ioctlsocket(socket, FIONBIO, &mode) == 0;
}

bool private_address(unsigned long network_address) noexcept {
    const auto ip = ntohl(network_address);
    return (ip & 0xff000000UL) == 0x7f000000UL || (ip & 0xff000000UL) == 0x0a000000UL ||
        (ip & 0xfff00000UL) == 0xac100000UL || (ip & 0xffff0000UL) == 0xc0a80000UL;
}

std::string_view trim(std::string_view value) {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1);
    return value;
}

std::string decode_plan_id(std::string_view value) {
    std::string result;
    const auto hex = [](char c) { return c >= '0' && c <= '9' ? c-'0' : c >= 'a' && c <= 'f' ? c-'a'+10 :
        c >= 'A' && c <= 'F' ? c-'A'+10 : -1; };
    for (std::size_t i=0;i<value.size();++i) {
        if (value[i] != '%') result += value[i];
        else {
            if (i+2 >= value.size() || hex(value[i+1]) < 0 || hex(value[i+2]) < 0) return {};
            result += static_cast<char>((hex(value[i+1]) << 4) | hex(value[i+2])); i += 2;
        }
    }
    if (result.empty() || result.size() > 160 || result.find_first_of("/\\:") != std::string::npos ||
        std::any_of(result.begin(),result.end(),[](unsigned char c){return c<32 || c==127;})) return {};
    return result;
}

// 固定 JSON 选择入口；拒绝分块、重复长度与管线请求，保持单请求单连接。
// 返回 0 表示尚未收齐，其他值为 HTTP 状态。
int request_target(std::string_view request, std::string& method, std::string& target, std::string& body) {
    const auto end = request.find("\r\n\r\n");
    if (end == std::string_view::npos) return request.size() > kMaximumHeader ? 431 : 0;
    if (end + 4 > kMaximumHeader) return 431;
    const auto line_end = request.find("\r\n");
    const auto line = request.substr(0, line_end);
    const auto first = line.find(' '), last = line.rfind(' ');
    if (first == std::string_view::npos || first == last || line.find(' ', first + 1) != last) return 400;
    if (line.substr(last + 1) != "HTTP/1.1" && line.substr(last + 1) != "HTTP/1.0") return 400;
    method = line.substr(0, first);
    if (method != "GET" && method != "POST") return 405;
    const auto path = line.substr(first + 1, last - first - 1);
    if (path.empty() || path.size() > 1024 || path.front() != '/') return 400;
    const bool radar_frame = path == "/radar/frame" || path.starts_with("/radar/frame?");
    const bool radar_frame_export = path == "/radar/frame-export.json";
    const bool radar_calibration = path == "/radar/calibrate.json";
    const bool radar_verify = path == "/radar/verify-spawn.json";
    const bool teleport = path == "/teleport.json";
    const bool teleport_ack = path == "/teleport/ack.json";
    const bool capture_note = path == "/radar/capture-note.json";
    const bool batch_start = path == "/acquire/batch.json";
    const bool batch_stop = path == "/acquire/stop.json";
    const bool marks = path == "/marks.json";
    const bool name_fixes = path == "/name-corrections.json";
    const bool auto_hud = path == "/auto-hud.json";
    const bool cycle_station = path == "/cycle-station.json";
    bool length_seen = false;
    std::size_t length = 0;
    std::string content_type, host, origin;
    for (auto begin = line_end + 2; begin < end; ) {
        const auto next = request.find("\r\n", begin);
        const auto entry = request.substr(begin, next - begin);
        const auto colon = entry.find(':');
        if (colon == std::string_view::npos || colon == 0 || entry.front() == ' ' || entry.front() == '\t') return 400;
        std::string name(entry.substr(0, colon));
        for (auto& c : name) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        const auto value = trim(entry.substr(colon + 1));
        if (name == "transfer-encoding" || name == "expect") return 400;
        if (name == "content-length") {
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(), length);
            const auto maximum = radar_frame ? kMaximumRadarFrameBody :
                radar_frame_export ? kMaximumTeleportBody :
                radar_calibration ? kMaximumRadarCalibrationBody :
                radar_verify ? kMaximumRadarVerifyBody :
                teleport ? kMaximumTeleportBody :
                teleport_ack ? kMaximumTeleportBody :
                capture_note ? kMaximumTeleportBody :
                batch_start ? kMaximumTeleportBody :
                batch_stop ? kMaximumTeleportBody :
                path == "/sync-marker.json" ? kMaximumSyncBody : kMaximumBody;
            if (length_seen || parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || length > maximum) return 400;
            length_seen = true;
        }
        if (name == "content-type") content_type = value;
        if (name == "host") host = value;
        if (name == "origin") origin = value;
        begin = next + 2;
    }
    target = path;
    if (method == "POST" && target != "/select.json" && target != "/sync-marker.json" && target != "/radar/self-color.json" &&
        !radar_frame && !radar_calibration && !radar_verify && !teleport &&
        !teleport_ack && !capture_note && !batch_start && !batch_stop && !marks && !name_fixes &&
        !auto_hud && !cycle_station && !radar_frame_export) return 405;
    if (method == "GET" && length != 0) return 400;
    const auto expected_type = radar_frame ? std::string("image/jpeg") : std::string("application/json");
    if (method == "POST" && (!length_seen || length == 0 || content_type != expected_type ||
        (!origin.empty() && origin != "http://" + host))) return 400;
    if (request.size() < end + 4 + length) return 0;
    if (request.size() != end + 4 + length) return 400;
    body = request.substr(end + 4);
    return 200;
}

std::string query_value(std::string_view target, std::string_view name) {
    const auto query = target.find('?');
    if (query == std::string_view::npos) return {};
    auto position = query + 1;
    while (position < target.size()) {
        const auto end = target.find('&',position);
        const auto entry = target.substr(position,end == std::string_view::npos ? target.size() - position : end - position);
        const auto equal = entry.find('=');
        if (equal != std::string_view::npos && entry.substr(0,equal) == name) {
            std::string value(entry.substr(equal + 1));
            // 只用于 map/team/request_id 等短值，拒绝控制字符和超长输入。
            if (value.size() > 128 || std::any_of(value.begin(),value.end(),
                    [](unsigned char c) { return c < 32 || c == 127; })) return {};
            return value;
        }
        if (end == std::string_view::npos) break;
        position = end + 1;
    }
    return {};
}

namespace {
bool read_three_numbers(const std::string& notes, std::size_t start, double& first, double& second, double& third) {
    const char* cursor = notes.c_str() + start;
    char* end = nullptr;
    first = std::strtod(cursor,&end);
    if (end == cursor) return false;
    cursor = end;
    second = std::strtod(cursor,&end);
    if (end == cursor) return false;
    cursor = end;
    third = std::strtod(cursor,&end);
    return end != cursor && std::isfinite(first) && std::isfinite(second) && std::isfinite(third);
}
} // namespace

ConsolePose parse_console_pose(const std::string& notes) {
    ConsolePose pose;
    if (const auto at = notes.find("setpos"); at != std::string::npos)
        pose.has_position = read_three_numbers(notes,at + 6,pose.x,pose.y,pose.z);
    if (const auto at = notes.find("setang"); at != std::string::npos)
        pose.has_angles = read_three_numbers(notes,at + 6,pose.yaw,pose.pitch,pose.roll);
    return pose;
}

std::string spawn_team(const std::string& name, const std::string& team) {
    if (!team.empty()) return team;
    return name.starts_with("CT") ? "CT" : "T";
}

std::string utc_timestamp() {
    const auto time = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm local{};
    gmtime_s(&local,&time);
    char buffer[32];
    std::strftime(buffer,sizeof(buffer),"%Y-%m-%dT%H:%M:%SZ",&local);
    return buffer;
}

} // namespace grenade_web::detail

namespace grenade_web {

using namespace detail;

bool Server::Impl::wait_socket(SOCKET socket, bool writing, Clock::time_point deadline) {
    while (!stopping && Clock::now() < deadline) {
        update_context();
        fd_set set; FD_ZERO(&set); FD_SET(socket, &set);
        timeval timeout{0, 10000};
        const auto result = select(0, writing ? nullptr : &set, writing ? &set : nullptr, nullptr, &timeout);
        if (result == SOCKET_ERROR) {
            if (socket == listener && !stopping) throw std::runtime_error("网页监听等待失败");
            return false;
        }
        if (result > 0) return true;
    }
    return false;
}

void Server::Impl::respond(SOCKET client, int status, std::string_view content_type, std::string_view body,
                           Clock::time_point deadline, std::string_view cache_control,
                           bool keep_alive) {
    const auto reason = status == 200 ? "OK" : status == 202 ? "Accepted" : status == 409 ? "Conflict" :
        status == 404 ? "Not Found" : status == 405 ? "Method Not Allowed" :
        status == 431 ? "Request Header Fields Too Large" : status == 503 ? "Service Unavailable" : "Bad Request";
    const auto conn_header = keep_alive
        ? std::string("Connection: keep-alive\r\nKeep-Alive: timeout=5\r\n")
        : std::string("Connection: close\r\n");
    const auto response = "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\nContent-Type: " +
        std::string(content_type) + "\r\nContent-Length: " + std::to_string(body.size()) +
        "\r\nCache-Control: " + std::string(cache_control) +
        "\r\nX-Content-Type-Options: nosniff\r\n" + conn_header +
        (status == 405 ? "Allow: GET, POST\r\n" : "") + "\r\n" + std::string(body);
    std::size_t sent = 0;
    while (sent < response.size() && wait_socket(client, true, deadline)) {
        const auto count = ::send(client, response.data() + sent, static_cast<int>(response.size() - sent), 0);
        if (count < 0 && WSAGetLastError() == WSAEWOULDBLOCK) continue;
        if (count <= 0) return;
        sent += static_cast<std::size_t>(count);
    }
}

bool Server::Impl::request_wants_keep_alive(std::string_view request) noexcept {
    const auto header_end = request.find("\r\n\r\n");
    if (header_end == std::string_view::npos) return false;
    const auto line_end = request.find("\r\n");
    if (line_end == std::string_view::npos) return false;
    bool explicit_keep_alive = false;
    bool explicit_close = false;
    for (std::size_t begin = line_end + 2; begin < header_end; ) {
        const auto next = request.find("\r\n", begin);
        if (next == std::string_view::npos || next > header_end) break;
        const auto entry = request.substr(begin, next - begin);
        const auto colon = entry.find(':');
        if (colon != std::string_view::npos) {
            std::string name(entry.substr(0, colon));
            for (auto& c : name) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
            if (name == "connection") {
                std::string val(trim(entry.substr(colon + 1)));
                for (auto& c : val) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
                if (val.find("close") != std::string::npos) explicit_close = true;
                if (val.find("keep-alive") != std::string::npos) explicit_keep_alive = true;
            }
        }
        begin = next + 2;
    }
    return explicit_keep_alive && !explicit_close;
}

// 返回 true 表示此客户端连接完成了 /radar/frame 且可继续作为 keep-alive 复用；否则调用方关闭 socket。
bool Server::Impl::handle(SOCKET client) {
    const auto deadline = Clock::now() + kRequestTimeout;
    std::string request;
    while (wait_socket(client, false, deadline)) {
        char buffer[2048];
        const auto count = recv(client, buffer, sizeof(buffer), 0);
        if (count < 0 && WSAGetLastError() == WSAEWOULDBLOCK) continue;
        if (count <= 0) return false;
        request.append(buffer, static_cast<std::size_t>(count));
        std::string method, target, body;
        const auto status = request_target(request,method,target,body);
        if (status == 0) continue;
        if (status != 200) { respond(client,status,"text/plain; charset=utf-8","请求格式或入口不支持",deadline); return false; }
        else if (method == "POST") {
            const bool radar_frame = target == "/radar/frame" || target.starts_with("/radar/frame?");
            const bool radar_frame_export = target == "/radar/frame-export.json";
            const bool radar_calibration = target == "/radar/calibrate.json";
            const bool radar_verify = target == "/radar/verify-spawn.json";
            const bool teleport = target == "/teleport.json";
            const bool teleport_ack = target == "/teleport/ack.json";
            const bool capture_note = target == "/radar/capture-note.json";
            const bool batch_start = target == "/acquire/batch.json";
            const bool batch_stop = target == "/acquire/stop.json";
            if (batch_start || batch_stop) {
                try {
                    if (batch_stop) {
                        batch_stopping.store(true);
                        {
                            std::lock_guard lock(mutex);
                            batch.running = false;
                        }
                        respond(client,200,"application/json; charset=utf-8",
                            Json{{"ok",true},{"state","stopping"}}.dump(),deadline);
                    } else {
                        const auto [code,result] = start_batch(deadline);
                        respond(client,code,"application/json; charset=utf-8",result,deadline);
                    }
                } catch (const std::exception& error) {
                    respond(client,409,"application/json; charset=utf-8",
                        Json{{"ok",false},{"reason",error.what()}}.dump(),deadline);
                }
                return false;
            }
            if (target == "/radar/self-color.json") {
                try {
                    set_radar_color(Json::parse(body,nullptr,false));
                    respond(client,200,"application/json; charset=utf-8",context_json(),deadline);
                } catch (const std::exception& error) {
                    respond(client,409,"application/json; charset=utf-8",
                        Json{{"ok",false},{"reason",error.what()}}.dump(),deadline);
                }
                return false;
            }
            if (target == "/marks.json") {
                try {
                    const auto document = Json::parse(body,nullptr,false);
                    respond(client,200,"application/json; charset=utf-8",set_mark(document),deadline);
                } catch (const std::exception& error) {
                    respond(client,409,"application/json; charset=utf-8",
                        Json{{"ok",false},{"reason",error.what()}}.dump(),deadline);
                }
                return false;
            }
            if (target == "/name-corrections.json") {
                try {
                    const auto document = Json::parse(body,nullptr,false);
                    respond(client,200,"application/json; charset=utf-8",set_name_fix(document),deadline);
                } catch (const std::exception& error) {
                    respond(client,409,"application/json; charset=utf-8",
                        Json{{"ok",false},{"reason",error.what()}}.dump(),deadline);
                }
                return false;
            }
            if (target == "/auto-hud.json") {
                try {
                    const auto document = Json::parse(body,nullptr,false);
                    respond(client,200,"application/json; charset=utf-8",set_auto_hud(document),deadline);
                } catch (const std::exception& error) {
                    respond(client,409,"application/json; charset=utf-8",
                        Json{{"ok",false},{"reason",error.what()}}.dump(),deadline);
                }
                return false;
            }
            if (target == "/cycle-station.json") {
                const auto gen = cycle_station_generation.fetch_add(1,std::memory_order_relaxed) + 1;
                respond(client,200,"application/json; charset=utf-8",
                    Json{{"ok",true},{"cycle_station_generation",gen}}.dump(),deadline);
                return false;
            }
            if (teleport || teleport_ack || capture_note) {
                try {
                    const auto document = Json::parse(body,nullptr,false);
                    if (teleport) {
                        if (!document.is_object() || !document.contains("plan_id") ||
                            !document["plan_id"].is_string())
                            throw std::runtime_error("传送请求缺少方案ID");
                        const auto plan_id = document["plan_id"].get<std::string>();
                        const auto path = catalog_path(plan_id,deadline);
                        std::ifstream file(path,std::ios::binary);
                        if (!file) throw std::runtime_error("方案文件不可读");
                        Json plan_document; file >> plan_document;
                        movement::timeline::Plan plan;
                        std::string parse_error;
                        if (!movement::timeline::parse_plan(plan_document,plan,parse_error))
                            throw std::runtime_error(parse_error);
                        const auto pose = parse_console_pose(plan.notes);
                        if (!pose.has_position || !pose.has_angles)
                            throw std::runtime_error("方案缺少setpos/setang，不能自动传送");
                        std::ostringstream command;
                        command << std::fixed << std::setprecision(3)
                            << "setpos " << pose.x << ' ' << pose.y << ' ' << pose.z
                            << "; setang " << pose.yaw << ' ' << pose.pitch << ' ' << pose.roll;
                        std::uint64_t request_id = 0;
                        {
                            std::lock_guard lock(mutex);
                            if (teleport_sequence == std::numeric_limits<std::uint64_t>::max())
                                throw std::runtime_error("传送请求代际已耗尽");
                            TeleportRequest request{++teleport_sequence,plan_id,command.str(),
                                document.value("capture",true),Clock::now()};
                            teleport_request = request;
                            request_id = request.id;
                        }
                        respond(client,200,"application/json; charset=utf-8",
                            Json{{"state","pending"},{"request_id",request_id},
                                {"plan_id",plan_id}}.dump(),deadline);
                    } else if (teleport_ack) {
                        if (!document.is_object() || !document.contains("id") ||
                            !document["id"].is_number_integer())
                            throw std::runtime_error("传送回执格式无效");
                        const auto id = document["id"].get<std::uint64_t>();
                        {
                            std::lock_guard lock(mutex);
                            if (teleport_request && teleport_request->id == id) teleport_request.reset();
                        }
                        respond(client,200,"application/json; charset=utf-8",
                            Json{{"ok",true}}.dump(),deadline);
                    } else {
                        if (!document.is_object() || !document.contains("plan_id") ||
                            !document["plan_id"].is_string())
                            throw std::runtime_error("采集记录缺少方案ID");
                        std::string reason;
                        const bool ok = radar && radar->record_capture_note(
                            document["plan_id"].get<std::string>(),reason);
                        if (!ok) respond(client,409,"application/json; charset=utf-8",
                            Json{{"ok",false},{"reason",reason}}.dump(),deadline);
                        else respond(client,200,"application/json; charset=utf-8",
                            Json{{"ok",true}}.dump(),deadline);
                    }
                } catch (const std::exception& error) {
                    respond(client,409,"application/json; charset=utf-8",
                        Json{{"ok",false},{"reason",error.what()}}.dump(),deadline);
                }
                return false;
            }
            if (radar_frame_export) {
                const auto document = Json::parse(body,nullptr,false);
                if (!document.is_object()) {
                    respond(client,409,"application/json; charset=utf-8",
                        Json{{"ok",false},{"reason","雷达帧导出请求必须为JSON对象"}}.dump(),deadline);
                } else if (!radar) {
                    respond(client,503,"application/json; charset=utf-8",
                        Json{{"ok",false},{"reason","雷达服务未启用"}}.dump(),deadline);
                } else {
                    std::string frame_path, metadata_path, reason;
                    if (!radar->export_frame_snapshot(frame_path,metadata_path,reason)) {
                        respond(client,409,"application/json; charset=utf-8",
                            Json{{"ok",false},{"reason",reason}}.dump(),deadline);
                    } else {
                        respond(client,200,"application/json; charset=utf-8",
                            Json{{"ok",true},
                                {"frame",std::filesystem::path(frame_path).filename().string()},
                                {"metadata",std::filesystem::path(metadata_path).filename().string()},
                                {"directory","frame-samples"}}.dump(),deadline);
                    }
                }
                return false;
            }
            if (radar_frame || radar_calibration || radar_verify) {
                if (!radar) {
                    respond(client,503,"application/json; charset=utf-8",
                        Json{{"valid",false},{"reason","雷达服务未启用"}}.dump(),deadline);
                } else if (radar_frame) {
                    radar::FrameMetadata metadata;
                    metadata.map = query_value(target,"map");
                    metadata.team = query_value(target,"team");
                    const auto request_id = query_value(target,"request_id");
                    const auto captured = query_value(target,"captured_at_ns");
                    if (!request_id.empty())
                        std::from_chars(request_id.data(),request_id.data() + request_id.size(),metadata.request_id);
                    if (!captured.empty())
                        std::from_chars(captured.data(),captured.data() + captured.size(),metadata.captured_at_ns);
                    const bool keep_alive = request_wants_keep_alive(request);
                    const bool async_mode = metadata.request_id == 0 &&
                        (query_value(target,"async") == "1" ||
                         (keep_alive && query_value(target,"sync") != "1"));
                    std::vector<std::uint8_t> jpeg(body.begin(),body.end());
                    const auto reply = async_mode
                        ? radar->submit_frame_async(std::move(jpeg),std::move(metadata),Clock::now())
                        : radar->submit_frame(jpeg,metadata,Clock::now());
                    respond(client,200,"application/json; charset=utf-8",
                        Json{{"valid",reply.valid},{"reason",reply.reason},
                            {"spawn_slot",reply.spawn_slot},{"confidence",reply.confidence}}.dump(),
                        deadline,"no-store",keep_alive);
                    return keep_alive;
                } else if (radar_verify) {
                    const auto document = Json::parse(body,nullptr,false);
                    std::string reason;
                    bool valid = document.is_object() && document.contains("map") &&
                        document["map"].is_string() && document.contains("team") &&
                        document["team"].is_string() && document.contains("slot") &&
                        document["slot"].is_number_integer() && document.contains("verified") &&
                        document["verified"].is_boolean();
                    const int slot = valid ? document["slot"].get<int>() : 0;
                    if (valid) valid = radar->set_spawn_verified(
                        document["map"].get<std::string>(),document["team"].get<std::string>(),
                        slot,document["verified"].get<bool>(),reason);
                    else reason = "雷达号位验证消息格式无效";
                    if (!valid) respond(client,409,"application/json; charset=utf-8",
                        Json{{"ok",false},{"reason",reason}}.dump(),deadline);
                    else respond(client,200,"application/json; charset=utf-8",
                        Json{{"ok",true},{"slot",slot},
                            {"verified",document["verified"].get<bool>()}}.dump(),deadline);
                } else {
                    const auto document = Json::parse(body,nullptr,false);
                    struct ParsedPoint {
                        int slot = 0;
                        double rx = 0, ry = 0;
                        std::string team;
                        bool has_world = false;
                        double x = 0, y = 0;
                    };
                    const auto point = [](const Json& value,ParsedPoint& parsed) {
                        if (!value.is_object() || !value.contains("slot") ||
                            !value["slot"].is_number_integer() || !value.contains("rx") ||
                            !value["rx"].is_number() || !value.contains("ry") ||
                            !value["ry"].is_number()) return false;
                        parsed.slot = value["slot"].get<int>();
                        parsed.rx = value["rx"].get<double>();
                        parsed.ry = value["ry"].get<double>();
                        if (value.contains("team")) {
                            if (!value["team"].is_string()) return false;
                            parsed.team = value["team"].get<std::string>();
                        }
                        if (value.contains("x") || value.contains("y")) {
                            if (!value["x"].is_number() || !value["y"].is_number()) return false;
                            parsed.x = value["x"].get<double>();
                            parsed.y = value["y"].get<double>();
                            parsed.has_world = true;
                        }
                        return parsed.slot > 0 && parsed.slot < 1000 &&
                            std::isfinite(parsed.rx) && std::isfinite(parsed.ry) &&
                            parsed.rx >= -4096 && parsed.rx <= 8192 &&
                            parsed.ry >= -4096 && parsed.ry <= 8192 &&
                            (!parsed.has_world || (std::isfinite(parsed.x) && std::isfinite(parsed.y) &&
                                std::abs(parsed.x) <= 20000 && std::abs(parsed.y) <= 20000));
                    };
                    radar::Calibration calibration;
                    std::string reason;
                    ParsedPoint first, second, third_point_data;
                    bool valid = document.is_object() && document.contains("map") &&
                        document["map"].is_string() && document.contains("team") &&
                        document["team"].is_string() && document.contains("point1") &&
                        document.contains("point2") && document["point2"].is_object() &&
                        point(document["point1"],first) && point(document["point2"],second);
                    bool has_third = false;
                    if (valid && document.contains("third")) {
                        valid = point(document["third"],third_point_data);
                        has_third = valid;
                    }
                    const auto map_name = valid ? radar::normalize_map_name(document["map"].get<std::string>()) : std::string{};
                    const auto default_team = valid ? document["team"].get<std::string>() : std::string{};
                    const auto resolve = [&](ParsedPoint& parsed) {
                        if (!parsed.has_world) {
                            radar::SpawnPoint spawn;
                            const auto team = parsed.team.empty() ? default_team : parsed.team;
                            if (!radar->spawn_point(map_name,team,parsed.slot,spawn)) return false;
                            parsed.x = spawn.x; parsed.y = spawn.y;
                        }
                        return true;
                    };
                    if (valid) valid = resolve(first) && resolve(second) &&
                        (!has_third || resolve(third_point_data));
                    if (!valid) reason = "雷达标定消息格式无效或号位不存在";
                    else {
                        std::optional<radar::CalibrationPoint> third;
                        if (has_third) third = radar::CalibrationPoint{
                            third_point_data.rx,third_point_data.ry,third_point_data.x,third_point_data.y};
                        valid = radar->calibrate_points(map_name,
                            {first.rx,first.ry,first.x,first.y},
                            {second.rx,second.ry,second.x,second.y},third,calibration,reason);
                    }
                    if (!valid) respond(client,409,"application/json; charset=utf-8",
                        Json{{"valid",false},{"reason",reason}}.dump(),deadline);
                    else respond(client,200,"application/json; charset=utf-8",
                        Json{{"valid",true},{"a",calibration.a},{"b",calibration.b},
                            {"c",calibration.c},{"d",calibration.d},
                            {"residual_px",calibration.residual_px}}.dump(),deadline);
                }
                return false;
            }
            try {
                const auto received = sync_steady_ns();
                const auto [code,result] = target == "/sync-marker.json" ? video_sync(body,received) : select_plan(body,deadline);
                respond(client,code,"application/json; charset=utf-8",result,deadline);
            } catch (const std::exception&) {
                respond(client,409,"application/json; charset=utf-8",Json{{"state","failed"},
                    {"reason",target == "/sync-marker.json" ? "视频同步消息无效或未能排队，请检查记录状态后重试" :
                        "方案文件已改变，请刷新清单后重选"}}.dump(),deadline);
            }
        }
        else if (target == "/") respond(client,404,"text/plain; charset=utf-8","手机选择入口已移除，请在主机OBS中按小键盘右键选择道具。",deadline);
        else if (target == "/obs-menu") respond(client,200,"text/html; charset=utf-8",kObsMenuPage,deadline);
        else if (target == "/auto-hud" || target.starts_with("/auto-hud?"))
            respond(client,200,"text/html; charset=utf-8",kAutoHudPage,deadline);
        else if (target == "/auto-hud.json")
            respond(client,200,"application/json; charset=utf-8",auto_hud_json(),deadline);
        else if (target == "/movement-hud.json") {
            std::string payload;
            { std::lock_guard lock(mutex); payload = movement_hud_payload; }
            respond(client,200,"application/json; charset=utf-8",payload,deadline);
        }
        else if (target == "/sync-status.json") respond(client,200,"application/json; charset=utf-8",sync_status_json(),deadline);
        else if (target == "/context.json") respond(client,200,"application/json; charset=utf-8",context_json(),deadline);
        else if (target == "/acquire/status.json") respond(client,200,"application/json; charset=utf-8",batch_status_json(),deadline);
        else if (target == "/radar/last-frame.jpg" || target.starts_with("/radar/last-frame.jpg?")) {
            if (!radar) respond(client,503,"application/json; charset=utf-8",
                Json{{"valid",false},{"reason","雷达服务未启用"}}.dump(),deadline);
            else {
                const auto bytes = radar->last_frame();
                if (bytes.empty()) respond(client,404,"application/json; charset=utf-8",
                    Json{{"valid",false},{"reason","尚无雷达帧"}}.dump(),deadline);
                else {
                    const std::string body(bytes.begin(),bytes.end());
                    respond(client,200,"image/jpeg",body,deadline);
                }
            }
        }
        else if (target == "/spawn-image.jpg" || target.starts_with("/spawn-image.jpg?")) {
            const auto map = radar::normalize_map_name(query_value(target,"map"));
            const auto team = std::string(query_value(target,"team"));
            bool valid_map = !map.empty() && map.size() <= 32;
            for (const char c : map) {
                if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      (c >= '0' && c <= '9') || c == '_')) { valid_map = false; break; }
            }
            if (!valid_map || (team != "T" && team != "CT")) {
                respond(client,400,"text/plain; charset=utf-8","出生点图参数无效",deadline);
                return false;
            }
            std::filesystem::path path;
            try {
                const auto plans = std::filesystem::u8path(config.plans_root);
                const auto short_map = map.starts_with("de_") ? map.substr(3) : map;
                const auto file = short_map + "-" + team + ".jpg";
                const std::filesystem::path candidates[] = {
                    plans.parent_path().parent_path() / "radar" / "spawn-images" / file,
                    plans.parent_path() / "radar" / "spawn-images" / file,
                    plans.parent_path().parent_path().parent_path() / "radar" / "spawn-images" / file,
                };
                for (const auto& candidate : candidates) {
                    std::error_code exists_error;
                    if (std::filesystem::exists(candidate,exists_error) && !exists_error) {
                        path = candidate; break;
                    }
                }
                if (path.empty()) {
                    std::error_code cwd_error;
                    auto directory = std::filesystem::current_path(cwd_error);
                    while (!cwd_error && !directory.empty()) {
                        const auto candidate = directory / "cache" / "radar" / "spawn-images" / file;
                        std::error_code exists_error;
                        if (std::filesystem::exists(candidate,exists_error) && !exists_error) {
                            path = candidate; break;
                        }
                        if (!directory.has_parent_path() || directory.parent_path() == directory) break;
                        directory = directory.parent_path();
                    }
                }
                if (path.empty()) path = candidates[0];
                const auto bytes = read_resource(path,8*1024*1024,deadline);
                respond(client,200,"image/jpeg",
                    std::string_view(reinterpret_cast<const char*>(bytes.data()),bytes.size()),deadline);
            } catch (const std::exception& error) {
                respond(client,404,"text/plain; charset=utf-8",
                    "该地图尚未导入出生点图\npath=" + path.string() + "\nerror=" + error.what(),deadline);
            }
        }
        else if (target == "/radar/position.json") {
            if (!radar) respond(client,503,"application/json; charset=utf-8",
                Json{{"valid",false},{"reason","雷达服务未启用"}}.dump(),deadline);
            else respond(client,200,"application/json; charset=utf-8",radar->position_json(Clock::now()),deadline);
        }
        else if (target == "/radar/station-radar.json") {
            if (!radar) respond(client,503,"application/json; charset=utf-8",
                Json{{"valid",false},{"reason","雷达服务未启用"}}.dump(),deadline);
            else {
                const auto text = radar->station_radar_json();
                if (text.empty()) respond(client,404,"application/json; charset=utf-8",
                    Json{{"valid",false},{"reason","尚无站位雷达映射"}}.dump(),deadline);
                else respond(client,200,"application/json; charset=utf-8",text,deadline);
            }
        }
        else if (target == "/marks.json") {
            try { respond(client,200,"application/json; charset=utf-8",marks_json(),deadline); }
            catch (const std::exception& error) {
                respond(client,503,"application/json; charset=utf-8",
                    Json{{"ok",false},{"reason",error.what()}}.dump(),deadline);
            }
        }
        else if (target == "/name-corrections.json") {
            try { respond(client,200,"application/json; charset=utf-8",name_fixes_json(),deadline); }
            catch (const std::exception& error) {
                respond(client,503,"application/json; charset=utf-8",
                    Json{{"ok",false},{"reason",error.what()}}.dump(),deadline);
            }
        }
        else if (target == "/selection.json") respond(client,200,"application/json; charset=utf-8",selection_json(),deadline);
        else if (target.starts_with("/reference.json?plan_id=") || target.starts_with("/reference/standing.png?plan_id=") ||
                 target.starts_with("/reference/aim.png?plan_id=") ||
                 target.starts_with("/reference/aim-preview.jpg?plan_id=")) {
            try {
                const auto query = std::string_view(target).substr(target.find("?plan_id=") + 9);
                const auto separator = query.find('&');
                std::string expected_revision;
                if (separator != std::string_view::npos) {
                    const auto revision = query.substr(separator);
                    if (!revision.starts_with("&revision=") || revision.size() != 74 ||
                        revision.substr(10).find_first_not_of("0123456789abcdef") != std::string_view::npos)
                        throw std::runtime_error("参考资源参数无效");
                    expected_revision = revision.substr(10);
                }
                const auto id = decode_plan_id(query.substr(0,separator));
                const auto kind = target.starts_with("/reference.json") ? "manifest" :
                    target.starts_with("/reference/standing") ? "standing" :
                    target.starts_with("/reference/aim-preview") ? "aim-preview" : "aim";
                const auto image_kind = !target.starts_with("/reference.json");
                const auto [type,bytes] = reference_resource(id,kind,deadline,expected_revision);
                respond(client,200,type,bytes,deadline,
                    (!expected_revision.empty() && image_kind)
                        ? std::string_view("private, max-age=31536000, immutable") : std::string_view("no-store"));
            } catch (const std::exception&) {
                respond(client,404,"application/json; charset=utf-8",Json{{"ready",false},
                    {"reason","这套方案的参考图尚未就绪，请在正确站位和瞄角按PgDn采集"}}.dump(),deadline);
            }
        }
        else if (target == "/capture-context.json") respond(client,200,"application/json; charset=utf-8",capture_context_json(deadline),deadline);
        else if (target == "/capture-context.json?role=standing") respond(client,200,"application/json; charset=utf-8",capture_context_json(deadline,true),deadline);
        else if (target == "/catalog.json") {
            std::string catalog_snapshot;
            if (refresh_catalog(deadline, &catalog_snapshot)) respond(client,200,"application/json; charset=utf-8",catalog_snapshot,deadline);
            else respond(client,503,"text/plain; charset=utf-8","道具清单读取失败",deadline);
        } else respond(client,404,"text/plain; charset=utf-8","页面不存在",deadline);
        return false;
    }
    return false;
}

void Server::Impl::run() noexcept {
    struct KeepAliveSlot {
        SOCKET socket = INVALID_SOCKET;
        Clock::time_point last_active{};
    };
    std::vector<KeepAliveSlot> keep_alive;
    auto close_all_keep_alive = [&]() {
        for (auto& slot : keep_alive) {
            if (slot.socket != INVALID_SOCKET) closesocket(slot.socket);
        }
        keep_alive.clear();
    };
    try {
        while (!stopping) {
            const auto now = Clock::now();
            for (auto it = keep_alive.begin(); it != keep_alive.end(); ) {
                if (it->socket == INVALID_SOCKET || now - it->last_active > std::chrono::seconds(5)) {
                    if (it->socket != INVALID_SOCKET) closesocket(it->socket);
                    it = keep_alive.erase(it);
                } else {
                    ++it;
                }
            }
            fd_set reads;
            FD_ZERO(&reads);
            FD_SET(listener, &reads);
            for (const auto& slot : keep_alive) FD_SET(slot.socket, &reads);
            timeval tv{0, 5000};
            const int ready = select(0, &reads, nullptr, nullptr, &tv);
            if (ready <= 0) {
                update_context();
                continue;
            }

            // 先处理已建立的 Keep-Alive 连接（如主机 OBS 14ms 雷达推流）。
            for (auto it = keep_alive.begin(); it != keep_alive.end(); ) {
                if (!FD_ISSET(it->socket, &reads)) {
                    ++it;
                    continue;
                }
                const SOCKET s = it->socket;
                if (handle(s)) {
                    it->last_active = Clock::now();
                    ++it;
                } else {
                    closesocket(s);
                    it = keep_alive.erase(it);
                }
            }

            if (FD_ISSET(listener, &reads)) {
                sockaddr_in peer{}; int size = sizeof(peer);
                SOCKET raw = accept(listener,reinterpret_cast<sockaddr*>(&peer),&size);
                if (raw == INVALID_SOCKET) {
                    const auto error = WSAGetLastError();
                    if (error == WSAEWOULDBLOCK || error == WSAECONNRESET) continue;
                    throw std::runtime_error("网页监听失败");
                }
                if (!private_address(peer.sin_addr.s_addr) || !nonblocking(raw)) {
                    closesocket(raw);
                    continue;
                }
                BOOL nodelay = TRUE;
                setsockopt(raw, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
                if (handle(raw)) {
                    if (keep_alive.size() >= 4) {
                        closesocket(keep_alive.front().socket);
                        keep_alive.erase(keep_alive.begin());
                    }
                    keep_alive.push_back({raw, Clock::now()});
                } else {
                    closesocket(raw);
                }
            }
        }
    } catch (const std::exception& error) {
        std::lock_guard lock(mutex); state.error = error.what();
        LOG_ERROR("grenade_web", "网页服务已停止：{}", state.error);
    } catch (...) {
        std::lock_guard lock(mutex); state.error = "网页服务发生未知异常";
    }
    close_all_keep_alive();
    std::lock_guard lock(mutex); state.running = false;
}

Server::Server() : impl_(std::make_unique<Impl>()) {}
Server::~Server() { stop(); }

bool Server::start(const Config& config, std::shared_ptr<weapon::GsiReceiver> gsi,
                   std::shared_ptr<radar::Service> radar) noexcept {
    stop();
    try {
        Log::register_module("grenade_web",LogLevel::INFO);
        if (!gsi || config.plans_root.empty()) throw std::runtime_error("网页缺少共享GSI或正式方案库路径");
        sockaddr_in address{}; address.sin_family = AF_INET; address.sin_port = htons(config.port);
        if (inet_pton(AF_INET,config.bind_address.c_str(),&address.sin_addr) != 1 ||
            (address.sin_addr.s_addr != INADDR_ANY && !private_address(address.sin_addr.s_addr)))
            throw std::runtime_error("网页仅允许绑定本机或局域网IPv4地址");
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2,2),&data) != 0) throw std::runtime_error("网页网络初始化失败");
        impl_->winsock = true;
        impl_->listener = socket(AF_INET,SOCK_STREAM,IPPROTO_TCP);
        BOOL exclusive = TRUE;
        if (impl_->listener == INVALID_SOCKET ||
            setsockopt(impl_->listener,SOL_SOCKET,SO_EXCLUSIVEADDRUSE,reinterpret_cast<const char*>(&exclusive),sizeof(exclusive)) != 0 ||
            bind(impl_->listener,reinterpret_cast<sockaddr*>(&address),sizeof(address)) != 0 ||
            listen(impl_->listener,16) != 0 || !nonblocking(impl_->listener)) throw std::runtime_error("网页端口绑定失败");
        int size = sizeof(address);
        if (getsockname(impl_->listener,reinterpret_cast<sockaddr*>(&address),&size) != 0) throw std::runtime_error("网页端口读取失败");
        impl_->config = config; impl_->gsi = std::move(gsi); impl_->radar = std::move(radar);
        impl_->color_revision=0;
        impl_->color_changed.store(false);
        impl_->clear_auto_hud_locked();
        if (impl_->radar) {
            impl_->restore_radar_color();
            impl_->radar->start_async_worker();
        }
        impl_->prefix = std::to_string(GetCurrentProcessId()) + "-" + std::to_string(++service_sequence) + "-" +
            std::to_string(Clock::now().time_since_epoch().count());
        impl_->identity.reset(); impl_->generation = 0; impl_->catalog.clear(); impl_->next_catalog = {};
        impl_->auto_switch_generation.store(0,std::memory_order_relaxed);
        impl_->cycle_station_generation.store(0,std::memory_order_relaxed);
        impl_->reference_cache.clear();
        impl_->preview_cache.clear();
        impl_->capture_identity.reset(); impl_->capture_generation = 0;
        {
            std::lock_guard lock(impl_->mutex);
            impl_->state = {true,ntohs(address.sin_port),{},local_urls(config,ntohs(address.sin_port))};
            impl_->capture_selection.reset(); impl_->capture_received = {}; impl_->capture_available = false;
            impl_->capture_standing_conflict = false; impl_->capture_aim_conflict = false;
            impl_->capture_reason.clear(); impl_->capture_revision = 0;
            impl_->selection_request.reset(); impl_->selection_sequence = 0; impl_->selection_delivered = false;
            impl_->selection_state = "idle"; impl_->selection_reason.clear(); impl_->selection_context.clear();
            impl_->sync_heartbeat = {}; impl_->sync_available = false; impl_->sync_conflict = false;
            impl_->sync_reason.clear(); impl_->sync_queue.clear(); impl_->sync_markers.clear();
            impl_->sync_discarded_records = 0;
        }
        impl_->stopping = false;
        impl_->worker = std::thread([this] { impl_->run(); });
        LOG_INFO("grenade_web", "道具网页已启动，端口={}", ntohs(address.sin_port));
        return true;
    } catch (const std::exception& error) {
        stop(); std::lock_guard lock(impl_->mutex); impl_->state.error = error.what(); return false;
    } catch (...) {
        stop(); std::lock_guard lock(impl_->mutex); impl_->state.error = "网页服务启动异常"; return false;
    }
}

void Server::publish_capture(std::shared_ptr<const debug_session::Snapshot> selection,
                            const AppConfig& controls, bool available, const std::string& reason) noexcept {
    try {
        const auto standing_conflict = capture_hotkey_conflicts(controls,0x21);
        const auto aim_conflict = capture_hotkey_conflicts(controls,0x22);
        const auto now = Clock::now();
        std::lock_guard lock(impl_->mutex);
        if (impl_->capture_standing_conflict != standing_conflict || impl_->capture_aim_conflict != aim_conflict)
            impl_->capture_received = {};
        impl_->capture_standing_conflict = standing_conflict; impl_->capture_aim_conflict = aim_conflict;
        impl_->publish_capture_locked(std::move(selection),available,reason,now);
    } catch (...) {
        std::lock_guard lock(impl_->mutex);
        impl_->capture_selection.reset(); impl_->capture_available = false;
        impl_->capture_received = {};
    }
}

void Server::publish_video_sync(const AppConfig& controls, bool available, const std::string& reason) noexcept {
    try {
        const auto conflict = capture_hotkey_conflicts(controls,0x76);
        const auto now = Clock::now();
        const auto bounded_reason = reason.substr(0,256);
        std::lock_guard lock(impl_->mutex);
        // 停止、切段或旧心跳恢复不能把未交付的旧标记带进新录制段。
        if (!available || conflict || (impl_->sync_heartbeat != Clock::time_point{} &&
            (now < impl_->sync_heartbeat || now >= impl_->sync_heartbeat + kCaptureHeartbeat))) impl_->clear_sync_locked();
        impl_->sync_available = available; impl_->sync_conflict = conflict;
        impl_->sync_reason = bounded_reason; impl_->sync_heartbeat = now;
    } catch (...) {
        std::lock_guard lock(impl_->mutex); impl_->clear_sync_locked();
        impl_->sync_available = false; impl_->sync_heartbeat = {};
    }
}

void Server::request_auto_select() noexcept {
    try { impl_->auto_switch_generation.fetch_add(1,std::memory_order_relaxed); } catch (...) {}
}

void Server::request_cycle_station() noexcept {
    try { impl_->cycle_station_generation.fetch_add(1,std::memory_order_relaxed); } catch (...) {}
}

std::optional<std::string> Server::poll_video_sync() noexcept {
    try {
        std::lock_guard lock(impl_->mutex);
        if (!impl_->sync_unavailable_locked(Clock::now()).empty()) { impl_->clear_sync_locked(); return {}; }
        if (impl_->sync_queue.empty()) return {};
        auto result = std::move(impl_->sync_queue.front()); impl_->sync_queue.pop_front();
        return result;
    } catch (...) { return {}; }
}

bool Server::poll_radar_color_change() noexcept {
    return impl_->color_changed.exchange(false);
}

std::optional<SelectionRequest> Server::poll_selection() noexcept {
    try {
        std::lock_guard lock(impl_->mutex);
        if (impl_->color_changed.load() || impl_->selection_state != "pending" || impl_->selection_delivered ||
            Clock::now() >= impl_->selection_deadline) return {};
        impl_->selection_delivered = true;
        return impl_->selection_request;
    } catch (...) { return {}; }
}

bool Server::selection_current(const SelectionRequest& request) const noexcept {
    try {
        if (!impl_->gsi) return false;
        const auto map = impl_->gsi->map_snapshot();
        const auto now = Clock::now();
        std::lock_guard lock(impl_->mutex);
        return !impl_->stopping && impl_->selection_state == "pending" && impl_->selection_request &&
            impl_->selection_request->id == request.id && impl_->selection_context == request.generation &&
            now < impl_->selection_deadline && map.valid && now >= map.received_at && now < map.valid_until &&
            map.map_name == request.map && map.context_epoch == request.map_epoch &&
            weapon::team_name(map.local_team) == request.team;
    } catch (...) { return false; }
}

void Server::finish_selection(const SelectionRequest& request,
                              std::shared_ptr<const debug_session::Snapshot> selection,
                              const std::string& reason) noexcept {
    try {
        const auto valid = selection_current(request);
        std::lock_guard lock(impl_->mutex);
        if (!impl_->selection_request || impl_->selection_request->id != request.id ||
            impl_->selection_request->generation != request.generation || impl_->selection_state != "pending") return;
        const bool ok = selection && valid && impl_->selection_context == request.generation;
        if (ok) impl_->publish_capture_locked(std::move(selection),impl_->capture_available,
                                             impl_->capture_reason,Clock::now());
        impl_->selection_state = ok ? "selected" : "failed";
        impl_->selection_reason = ok ? "" : !valid ? "地图、阵营或请求已改变，请重新选择" :
            reason.empty() ? "当前状态不允许切换方案" : reason.substr(0,512);
    } catch (...) {}
}

void Server::stop() noexcept {
    impl_->stopping = true;
    impl_->batch_stopping = true;
    if (impl_->batch_worker.joinable()) impl_->batch_worker.join();
    if (impl_->worker.joinable()) impl_->worker.join();
    if (impl_->radar) impl_->radar->stop_async_worker();
    // 工作线程已退出，关闭监听不会与 accept/select 竞争或复用句柄。
    if (impl_->listener != INVALID_SOCKET) closesocket(impl_->listener);
    impl_->listener = INVALID_SOCKET;
    if (impl_->winsock) WSACleanup();
    impl_->winsock = false; impl_->gsi.reset();
    std::lock_guard lock(impl_->mutex);
    impl_->movement_hud_payload = R"({"matched":false,"state":"idle"})";
    impl_->state.running = false;
    impl_->batch = {};
    impl_->capture_selection.reset(); impl_->capture_available = false; impl_->capture_received = {};
    impl_->selection_request.reset(); impl_->selection_state = "idle"; impl_->selection_context.clear();
    impl_->sync_heartbeat = {}; impl_->sync_available = false; impl_->sync_conflict = false;
    impl_->sync_reason.clear(); impl_->clear_sync_locked();
}

Snapshot Server::snapshot() const {
    std::lock_guard lock(impl_->mutex);
    auto result = impl_->state; result.video_sync_discarded_records = impl_->sync_discarded_records;
    return result;
}

void Server::publish_movement_hud(std::string payload) noexcept {
    try {
        std::lock_guard lock(impl_->mutex);
        impl_->movement_hud_payload = payload.empty()
            ? std::string(R"({"matched":false,"state":"idle"})") : std::move(payload);
    } catch (...) {}
}

} // namespace grenade_web
