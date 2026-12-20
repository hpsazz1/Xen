#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <WinSock2.h>
#include <WS2tcpip.h>
#include <iphlpapi.h>
#include <bcrypt.h>
#ifdef ERROR
#undef ERROR
#endif
#include "grenade_web/server.h"
#include "grenade_obs_page.h"
#include "movement/timeline.h"
#include "debug_session/debug_session.h"
#include "grenade_alignment/grenade_alignment.h"
#include "weapon/weapon.h"
#include "radar/radar.h"
#include "radar/service.h"
#include "log/log.h"
#include <nlohmann/json.hpp>
#include <opencv2/imgcodecs.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <set>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <tuple>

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

namespace grenade_web {
namespace {
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
constexpr std::size_t kMaximumHeader = 8192;
constexpr std::size_t kMaximumBody = 1024;
constexpr std::size_t kMaximumSyncBody = 4096;
constexpr std::size_t kMaximumRadarFrameBody = 256 * 1024;
constexpr std::size_t kMaximumRadarCalibrationBody = 4096;
constexpr std::size_t kMaximumRadarVerifyBody = 4096;
constexpr std::size_t kMaximumTeleportBody = 4096;
constexpr std::size_t kMaximumResponse = 8 * 1024 * 1024;
constexpr std::size_t kMaximumCatalogEntries = 8192;
constexpr std::size_t kMaximumPlanBytes = 16 * 1024 * 1024;
constexpr std::size_t kMaximumCatalogBytes = 32 * 1024 * 1024;
constexpr auto kCatalogTimeout = std::chrono::milliseconds(5000);
constexpr auto kRequestTimeout = std::chrono::seconds(5);
constexpr auto kCaptureHeartbeat = std::chrono::seconds(1);
constexpr std::size_t kMaximumCapturePlan = 1024 * 1024;
constexpr std::size_t kMaximumSyncQueue = 16, kMaximumSyncMarkers = 64;
constexpr std::int64_t kMaximumSyncRoundTripNs = 2000000000;
std::atomic<std::uint64_t> service_sequence{0};

struct ScopedSocket {
    SOCKET value = INVALID_SOCKET;
    ~ScopedSocket() { if (value != INVALID_SOCKET) closesocket(value); }
};
bool nonblocking(SOCKET socket) {
    u_long mode = 1;
    return ioctlsocket(socket, FIONBIO, &mode) == 0;
}
bool private_address(unsigned long network_address) noexcept {
    const auto ip = ntohl(network_address);
    return (ip & 0xff000000UL) == 0x7f000000UL || (ip & 0xff000000UL) == 0x0a000000UL ||
        (ip & 0xfff00000UL) == 0xac100000UL || (ip & 0xffff0000UL) == 0xc0a80000UL;
}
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
class CatalogLimit final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};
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
bool capture_hotkey_conflicts(const AppConfig& config, int virtual_key) {
    const auto contains = [virtual_key](const auto& keys) { return std::find(keys.begin(),keys.end(),virtual_key) != keys.end(); };
    const auto& key = config.keyboard;
    if (contains(key.aim_hold_virtual_keys) || contains(key.emergency_virtual_keys) ||
        contains(key.runtime_toggle_virtual_keys) ||
        contains(key.anomaly_mark_virtual_keys) ||
        (key.debug_test_enabled && contains(key.debug_test_virtual_keys))) return true;
    if (key.grenade_assist_enabled && (contains(key.grenade_menu_virtual_keys) || contains(key.grenade_align_virtual_keys) ||
        contains(key.grenade_throw_virtual_keys) || contains(key.grenade_cancel_virtual_keys))) return true;
    return (config.trigger.enabled && config.trigger.fire_enabled && config.trigger.hold_virtual_key == virtual_key) ||
        (config.recoil.enabled && config.recoil.hold_virtual_key == virtual_key) ||
        (config.auto_stop.enabled && (config.auto_stop.activation_virtual_key == virtual_key || contains(config.auto_stop.release_virtual_keys))) ||
        (config.movement.enabled && ((config.movement.spin_enabled && config.movement.spin_trigger == movement::Trigger::KEY &&
            config.movement.spin_virtual_key == virtual_key) || (config.movement.large_enabled &&
            config.movement.large_trigger == movement::Trigger::KEY && config.movement.large_virtual_key == virtual_key)));
}
std::int64_t sync_steady_ns() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}
bool sync_identifier(const Json& document, const char* key) {
    const auto value = document.find(key);
    if (value == document.end() || !value->is_string()) return false;
    const auto& text = value->get_ref<const std::string&>();
    return !text.empty() && text.size() <= 96 &&
        text.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-") == std::string::npos;
}
bool sync_stamp(const Json& document, const char* key, std::int64_t& result) {
    const auto value = document.find(key);
    if (value == document.end() || !value->is_string()) return false;
    const auto& text = value->get_ref<const std::string&>();
    if (text.empty() || text.size() > 19 || text.find_first_not_of("0123456789") != std::string::npos) return false;
    const auto parsed = std::from_chars(text.data(),text.data() + text.size(),result);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() && result > 0;
}
// 所有差先在各自时钟域内计算；巨大跨机纪元不得先转double相减。
bool sync_mapped_time(std::int64_t source_paint, std::int64_t source_send,
                      std::int64_t auxiliary_received, std::int64_t half_round_trip,
                      std::int64_t& mapped) noexcept {
    const auto before_send = source_send - source_paint;
    if (auxiliary_received <= before_send || auxiliary_received - before_send <= half_round_trip) return false;
    mapped = auxiliary_received - before_send - half_round_trip;
    return true;
}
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
    const bool align_grenade = path == "/align-grenade.json";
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
    if (method == "POST" && target != "/select.json" && target != "/sync-marker.json" &&
        !radar_frame && !radar_calibration && !radar_verify && !teleport &&
        !teleport_ack && !capture_note && !batch_start && !batch_stop && !marks && !name_fixes &&
        !auto_hud && !align_grenade && !cycle_station && !radar_frame_export) return 405;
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
struct ConsolePose {
    bool has_position = false, has_angles = false;
    double x = 0, y = 0, z = 0;
    double yaw = 0, pitch = 0, roll = 0;
};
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
}

struct Server::Impl {
    mutable std::mutex mutex;
    std::mutex marks_mutex;
    std::mutex auto_hud_mutex;
    std::uint64_t hud_spawn_generation = 0;
    Json auto_hud = Json{{"schema_version",1},{"matched",false},{"auto_selected",false},
        {"position_matched",false},{"position_distance",0.0},{"selected",false},
        {"auto_walk_range",200.0},{"spawn",false},
        {"has_target_angles",false},{"target_yaw",0.0},{"target_pitch",0.0},
        {"station_plan_index",0},{"station_plan_count",0},
        {"station",""},{"coordinate",""},{"held",""},{"target_item",""},{"plan",""},{"plan_id",""},{"reason",""}};
    Snapshot state;
    Config config;
    std::shared_ptr<weapon::GsiReceiver> gsi;
    std::shared_ptr<radar::Service> radar;
    std::atomic<bool> stopping{false};
    // 游戏内“切换自动推荐”与“同站位多点位循环切换”按键代际；页面消费变化，不直接控制设备。
    std::atomic<std::uint64_t> auto_switch_generation{0};
    std::atomic<std::uint64_t> cycle_station_generation{0};
    std::optional<std::string> pending_align_plan_id;
    std::thread worker;
    SOCKET listener = INVALID_SOCKET;
    bool winsock = false;
    std::string prefix;
    std::uint64_t generation = 0;
    std::optional<std::tuple<bool, std::string, weapon::Team, std::uint64_t>> identity;
    weapon::MapSnapshot current;
    std::string catalog;
    Clock::time_point next_catalog{};
    std::shared_ptr<const debug_session::Snapshot> capture_selection;
    Clock::time_point capture_received{};
    bool capture_available = false;
    bool capture_standing_conflict = false, capture_aim_conflict = false;
    std::string capture_reason;
    std::uint64_t capture_revision = 0, capture_generation = 0;
    std::optional<std::tuple<std::uint64_t,std::uint64_t,bool,std::string>> capture_identity;
    std::optional<SelectionRequest> selection_request;
    std::uint64_t selection_sequence = 0;
    bool selection_delivered = false;
    std::string selection_state = "idle", selection_reason, selection_context;
    Clock::time_point selection_deadline{};
    std::map<std::string,std::pair<std::string,std::string>> reference_cache;
    struct PreviewCacheEntry { std::string identity, revision, bytes; };
    std::map<std::string,PreviewCacheEntry> preview_cache;
    Clock::time_point sync_heartbeat{};
    bool sync_available = false, sync_conflict = false;
    std::string sync_reason;
    std::deque<std::string> sync_queue;
    std::uint64_t sync_discarded_records = 0;
    struct SyncMarker {
        Json paint, receipt;
        std::int64_t received = 0, replied = 0;
        std::string reply;
    };
    // 会话内最多64个唯一编号，重启清空；拒绝超量而不驱逐后复活旧编号。
    std::map<std::string,SyncMarker> sync_markers;
    struct TeleportRequest {
        std::uint64_t id = 0;
        std::string plan_id, command;
        bool capture = false;
        Clock::time_point created{};
        std::string warmup;
    };
    std::optional<TeleportRequest> teleport_request;
    std::uint64_t teleport_sequence = 0;
    std::string movement_hud_payload = R"({"matched":false,"state":"idle"})";
    struct BatchState {
        bool running = false;
        std::size_t total = 0, done = 0;
        std::string current_plan, error;
    } batch;
    std::vector<std::string> batch_queue;
    std::atomic<bool> batch_stopping{false};
    std::thread batch_worker;

    void clear_sync_locked() noexcept {
        const auto discarded = static_cast<std::uint64_t>(sync_queue.size());
        sync_discarded_records += std::min(discarded,std::numeric_limits<std::uint64_t>::max() - sync_discarded_records);
        sync_queue.clear(); sync_markers.clear();
    }

    std::string sync_unavailable_locked(Clock::time_point now) const {
        if (!state.running || stopping) return "同步服务未运行";
        if (sync_conflict) return "F7已被Xen控制占用，Ctrl+F7视频打点未启用";
        if (!sync_available) return sync_reason.empty() ? "详细运行记录未就绪" : sync_reason;
        if (sync_heartbeat == Clock::time_point{} || now < sync_heartbeat || now >= sync_heartbeat + kCaptureHeartbeat)
            return "App录制心跳已过期";
        return {};
    }
    std::string sync_status_json() {
        std::lock_guard lock(mutex);
        const auto reason = sync_unavailable_locked(Clock::now());
        return Json{{"available",reason.empty()},{"reason",reason},{"shortcut","Ctrl+F7"},
            {"pending_records",sync_queue.size()},{"discarded_records",sync_discarded_records}}.dump();
    }
    std::pair<int,std::string> video_sync(const std::string& body, std::int64_t received) {
        const auto failure = [](int status, const std::string& reason) {
            return std::pair<int,std::string>{status,Json{{"state","failed"},{"reason",reason}}.dump()};
        };
        // 固定小消息，拒绝重复键；不能让重复时间字段产生两种解释。
        std::vector<std::set<std::string>> keys;
        const auto document = Json::parse(body,[&](int depth, Json::parse_event_t event, Json& value) {
            if (depth > 4) return false;
            if (event == Json::parse_event_t::object_start) keys.emplace_back();
            if (event == Json::parse_event_t::key && !keys.back().insert(value.get<std::string>()).second)
                throw std::runtime_error("视频同步消息包含重复字段");
            if (event == Json::parse_event_t::object_end) keys.pop_back();
            return true;
        },false);
        if (!document.is_object() || !document.contains("schema") || !document["schema"].is_number_integer() ||
            document["schema"] != 1 || !document.contains("stage") || !document["stage"].is_string() ||
            !document.contains("duration_ms") || !document["duration_ms"].is_number_integer() || document["duration_ms"] != 2000 ||
            !sync_identifier(document,"marker_id") || !sync_identifier(document,"source_session"))
            return failure(400,"视频同步消息格式无效");
        const auto stage = document["stage"].get<std::string>();
        const bool paint = stage == "paint", receipt = stage == "receipt";
        if ((!paint && !receipt) || document.size() != (paint ? 10 : 13)) return failure(400,"视频同步阶段或字段无效");
        std::int64_t paint_begin = 0, paint_end = 0, paint_system = 0, sent = 0, send_system = 0;
        if (!sync_stamp(document,"source_paint_begin_steady_ns",paint_begin) ||
            !sync_stamp(document,"source_paint_end_steady_ns",paint_end) ||
            !sync_stamp(document,"source_paint_system_unix_ns",paint_system) ||
            !sync_stamp(document,"source_send_steady_ns",sent) ||
            !sync_stamp(document,"source_send_system_unix_ns",send_system) ||
            paint_end < paint_begin || sent < paint_end || paint_end - paint_begin > kMaximumSyncRoundTripNs)
            return failure(400,"视频同步绘制或发送时间无效");
        const auto marker_id = document["marker_id"].get<std::string>();
        std::lock_guard lock(mutex);
        if (const auto reason = sync_unavailable_locked(Clock::now()); !reason.empty()) return failure(409,reason);
        auto existing = sync_markers.find(marker_id);
        if (paint) {
            if (existing != sync_markers.end()) return existing->second.paint == document
                ? std::pair<int,std::string>{200,existing->second.reply} : failure(409,"同步编号已经对应其他绘制消息");
            if (sync_markers.size() >= kMaximumSyncMarkers) return failure(409,"本服务会话已达到64个同步编号上限，请结束录制后重开Xen");
            if (sync_queue.size() >= kMaximumSyncQueue) return failure(409,"视频同步归档队列已满，请稍后重试");
            SyncMarker marker; marker.paint = document; marker.received = received;
            // 这是响应准备时间，不称为网卡发出时间或视频呈现时刻。
            marker.replied = sync_steady_ns();
            const Json reply{{"state","queued"},{"archive_status","pending_app_delivery"},{"marker_id",marker_id},
                {"aux_received_steady_ns",std::to_string(marker.received)},
                {"aux_replied_steady_ns",std::to_string(marker.replied)}};
            marker.reply = reply.dump();
            auto metadata = document;
            metadata["aux_received_steady_ns"] = std::to_string(marker.received);
            metadata["aux_replied_steady_ns"] = std::to_string(marker.replied);
            metadata["video_pts_ns"] = nullptr; metadata["capture_verified"] = false;
            metadata["clock_mapping_available"] = false;
            // 先完成可能分配的操作，避免异常后留下已记幂等却没有交付的数据。
            auto serialized = metadata.dump();
            sync_markers.emplace(marker_id,std::move(marker));
            try { sync_queue.push_back(std::move(serialized)); }
            catch (...) { sync_markers.erase(marker_id); throw; }
            return {200,reply.dump()};
        }
        if (existing == sync_markers.end()) return failure(409,"同步绘制编号不存在或服务已经重启");
        auto& marker = existing->second;
        std::int64_t source_received = 0, echoed_received = 0, echoed_replied = 0;
        if (!sync_stamp(document,"source_reply_received_steady_ns",source_received) ||
            !sync_stamp(document,"aux_received_steady_ns",echoed_received) ||
            !sync_stamp(document,"aux_replied_steady_ns",echoed_replied)) return failure(400,"视频同步回执时间格式无效");
        auto expected = marker.paint; expected["stage"] = "receipt";
        expected["source_reply_received_steady_ns"] = document["source_reply_received_steady_ns"];
        expected["aux_received_steady_ns"] = std::to_string(marker.received);
        expected["aux_replied_steady_ns"] = std::to_string(marker.replied);
        if (document != expected || echoed_received != marker.received || echoed_replied != marker.replied)
            return failure(409,"视频同步回执与实际绘制或服务时间不匹配");
        if (!marker.receipt.is_null()) return marker.receipt == document
            ? std::pair<int,std::string>{200,marker.reply} : failure(409,"同步编号已经对应其他回执");
        if (source_received < sent) return failure(409,"视频同步主机回执时间倒退");
        const auto source_elapsed = source_received - sent;
        const auto auxiliary_elapsed = marker.replied - marker.received;
        if (source_elapsed < auxiliary_elapsed || source_elapsed - auxiliary_elapsed > kMaximumSyncRoundTripNs)
            return failure(409,"视频同步往返时间无效或超过2秒");
        const auto round_trip = source_elapsed - auxiliary_elapsed;
        const auto half_round_trip = round_trip / 2;
        std::int64_t mapped_begin = 0, mapped_end = 0;
        if (!sync_mapped_time(paint_begin,sent,marker.received,half_round_trip,mapped_begin) ||
            !sync_mapped_time(paint_end,sent,marker.received,half_round_trip,mapped_end))
            return failure(409,"视频同步映射超出本地有效时间域");
        if (sync_queue.size() >= kMaximumSyncQueue) return failure(409,"视频同步归档队列已满，请稍后重试回执");
        auto metadata = document;
        metadata["receipt_received_aux_steady_ns"] = std::to_string(received);
        metadata["mapped_paint_begin_aux_steady_ns"] = std::to_string(mapped_begin);
        metadata["mapped_paint_end_aux_steady_ns"] = std::to_string(mapped_end);
        // 先取整数差，保留1ns量化上界；误差不包含绘制到捕获及编码采样。
        metadata["offset_aux_minus_source_ns"] = std::to_string((marker.received - sent) - half_round_trip);
        metadata["offset_rounding_ns"] = std::to_string(round_trip % 2);
        metadata["network_round_trip_ns"] = std::to_string(round_trip);
        metadata["network_uncertainty_ns"] = std::to_string(half_round_trip + round_trip % 2);
        metadata["uncertainty_scope"] = "network_exchange_only; excludes_paint_to_video_capture_and_video_sampling";
        metadata["video_pts_ns"] = nullptr; metadata["capture_verified"] = false;
        metadata["clock_mapping_available"] = true;
        auto saved_receipt = document;
        auto serialized = metadata.dump();
        sync_queue.push_back(std::move(serialized));
        marker.receipt = std::move(saved_receipt);
        return {200,marker.reply};
    }

    // 调用方持有mutex；普通心跳和手机选择完成共用同一快照/版本发布规则。
    void publish_capture_locked(std::shared_ptr<const debug_session::Snapshot> selection,
                                bool available, const std::string& reason, Clock::time_point now) {
        const auto& old = capture_selection;
        const bool changed = capture_available != available || capture_reason != reason ||
            now >= capture_received + kCaptureHeartbeat || static_cast<bool>(old) != static_cast<bool>(selection) ||
            (old && selection && old != selection &&
                (old->generation != selection->generation || old->state != selection->state ||
                 old->busy != selection->busy || old->physical != selection->physical ||
                 old->cleanup_unknown != selection->cleanup_unknown || old->movement_recording != selection->movement_recording ||
                 old->movement_test_enabled != selection->movement_test_enabled || old->movement_test_mode != selection->movement_test_mode ||
                 old->grenade_selected_path != selection->grenade_selected_path ||
                 old->grenade_loaded_revision != selection->grenade_loaded_revision ||
                 old->grenade_current != selection->grenade_current || old->grenade_baseline != selection->grenade_baseline));
        if (changed) {
            if (capture_revision == std::numeric_limits<std::uint64_t>::max()) {
                capture_selection.reset(); capture_available = false;
                capture_reason = "采集状态代际已耗尽"; return;
            }
            ++capture_revision;
        }
        capture_selection = std::move(selection); capture_received = now;
        capture_available = available; capture_reason = reason;
    }

    void update_context() {
        current = gsi->map_snapshot();
        const auto now = Clock::now();
        if (!current.valid || current.map_name.empty() || now < current.received_at || now >= current.valid_until) {
            current.valid = false; current.map_name.clear(); current.local_team = weapon::Team::UNKNOWN;
        }
        if (radar) {
            const auto weapon_snapshot = gsi->snapshot();
            auto phase = radar::RoundPhase::UNKNOWN;
            switch (weapon_snapshot.round_phase) {
            case weapon::RoundPhase::WARMUP: phase = radar::RoundPhase::WARMUP; break;
            case weapon::RoundPhase::FREEZETIME: phase = radar::RoundPhase::FREEZETIME; break;
            case weapon::RoundPhase::LIVE: phase = radar::RoundPhase::LIVE; break;
            case weapon::RoundPhase::OVER: phase = radar::RoundPhase::OVER; break;
            default: break;
            }
            const auto team = current.local_team == weapon::Team::T ? "T" :
                current.local_team == weapon::Team::CT ? "CT" : "";
            const bool local_alive = weapon_snapshot.identity_match && weapon_snapshot.player_playing &&
                weapon_snapshot.player_health && *weapon_snapshot.player_health > 0;
            radar->update_game(current.valid ? current.map_name : "", team, phase, now, local_alive,
                weapon_snapshot.carries_c4 && weapon_snapshot.team == weapon::Team::T,
                weapon_snapshot.round_number);
        }
        const auto next = std::make_tuple(current.valid, current.map_name, current.local_team, current.context_epoch);
        if (!identity || next != *identity) {
            if (generation == std::numeric_limits<std::uint64_t>::max()) throw std::runtime_error("网页状态代际已耗尽");
            ++generation; identity = next;
            std::lock_guard lock(mutex);
            selection_context = prefix + "-" + std::to_string(generation);
            if (selection_request) {
                selection_state = "failed";
                selection_reason = "地图或阵营已改变，请重新选择";
            }
        }
        std::lock_guard lock(mutex);
        if (selection_state == "pending" && now >= selection_deadline) {
            selection_state = "failed"; selection_reason = "方案载入超时，请重新选择";
        }
    }
    std::string selection_json() {
        update_context();
        std::lock_guard lock(mutex);
        Json result{{"state",selection_state},{"reason",selection_reason},
            {"request_id",selection_request ? std::to_string(selection_request->id) : ""},
            {"plan_id",selection_request ? selection_request->plan_id : ""},
            {"generation",selection_request ? selection_request->generation : selection_context},
            {"actual_plan_id",""},{"guidance",{{"state","hidden"},{"plan_id",""},{"message",""}}}};
        const auto& selected = capture_selection;
        if (selected && current.valid && Clock::now() < capture_received + kCaptureHeartbeat &&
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
    std::filesystem::path marks_path() const {
        if (config.plans_root.empty()) throw std::runtime_error("缺少正式方案库路径");
        return std::filesystem::u8path(config.plans_root).parent_path() / "review-marks.json";
    }
    Json read_marks() {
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
    std::string marks_json() {
        std::lock_guard lock(marks_mutex);
        return read_marks().dump();
    }
    std::string set_mark(const Json& body) {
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
        std::ofstream output(marks_path(),std::ios::binary | std::ios::trunc);
        if (!output) throw std::runtime_error("复核标记文件不可写");
        output << document.dump(2) << '\n';
        if (!output) throw std::runtime_error("复核标记文件写入失败");
        return document.dump();
    }
    std::filesystem::path name_fixes_path() const {
        if (config.plans_root.empty()) throw std::runtime_error("缺少正式方案库路径");
        return std::filesystem::u8path(config.plans_root).parent_path() / "name-corrections.json";
    }
    Json read_name_fixes() {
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
    std::string name_fixes_json() {
        std::lock_guard lock(marks_mutex);
        return read_name_fixes().dump();
    }
    std::string set_name_fix(const Json& body) {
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
        std::ofstream output(name_fixes_path(),std::ios::binary | std::ios::trunc);
        if (!output) throw std::runtime_error("中文名纠错文件不可写");
        output << document.dump(2) << '\n';
        if (!output) throw std::runtime_error("中文名纠错文件写入失败");
        return document.dump();
    }
    // 页面可能在离位、死亡或换回合后才发送上一轮的 HUD。只展示服务仍持有的同代确认。
    void check_hud_spawn_locked(const std::optional<radar::ConfirmedSpawn>& spawn) {
        const auto fixed = auto_hud.value("confirmed_spawn",std::string{});
        if (!radar || fixed.empty()) return;
        if (spawn && spawn->generation == hud_spawn_generation &&
            spawn->team + std::to_string(spawn->slot) == fixed) return;
        auto_hud = Json{{"schema_version",1},{"matched",false},{"auto_selected",false},
            {"auto_recommended",false},{"spawn",false},{"confirmed_spawn",""},
            {"position_matched",false},{"position_pending",false},{"position_distance",0.0},
            {"plan_id",""},{"selected",false},{"reason","出生号位尚未确认或已失效"}};
        hud_spawn_generation = 0;
    }
    std::string auto_hud_json() {
        const auto spawn = radar ? radar->confirmed_spawn() : std::nullopt;
        std::lock_guard lock(auto_hud_mutex);
        check_hud_spawn_locked(spawn);
        return auto_hud.dump();
    }
    std::string set_auto_hud(const Json& body) {
        if (!body.is_object()) throw std::runtime_error("自动点位 HUD 请求格式无效");
        const auto text = [&](const char* key,std::size_t limit) {
            if (!body.contains(key)) return std::string{};
            if (!body[key].is_string()) throw std::runtime_error("自动点位 HUD 字段类型无效");
            const auto value = body[key].get<std::string>();
            if (value.size() > limit || value.find_first_of("\r\n\t") != std::string::npos)
                throw std::runtime_error("自动点位 HUD 字段非法");
            return value;
        };
        // 用户已确认恢复 OBS 自动走位：新目标的初次触发仍需距离 >8u（插件
        // walk_settled_ 初始 true），<=5u 停止；出生点范围内由插件继续禁止走位。
        const bool auto_recommendation = body.value("auto_recommended", body.value("auto_selected", false));
        double auto_walk_range = body.value("auto_walk_range", 200.0);
        if (!std::isfinite(auto_walk_range)) auto_walk_range = 200.0;
        auto_walk_range = std::clamp(auto_walk_range, 8.0, 200.0);
        const bool has_target_angles = body.value("has_target_angles", false) &&
            body.contains("target_yaw") && body["target_yaw"].is_number() &&
            body.contains("target_pitch") && body["target_pitch"].is_number() &&
            std::isfinite(body["target_yaw"].get<double>()) &&
            std::isfinite(body["target_pitch"].get<double>());
        const double target_yaw = has_target_angles ? body["target_yaw"].get<double>() : 0.0;
        const double target_pitch = has_target_angles
            ? std::clamp(body["target_pitch"].get<double>(), -89.0, 89.0) : 0.0;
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
            {"auto_walk_range",auto_walk_range},
            {"spawn",body.value("spawn",false)},
            {"has_target_angles",has_target_angles},
            {"target_yaw",target_yaw},
            {"target_pitch",target_pitch},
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
        std::lock_guard lock(auto_hud_mutex);
        auto_hud = std::move(document);
        hud_spawn_generation = spawn && generation_text == std::to_string(spawn->generation)
            ? spawn->generation : 0;
        check_hud_spawn_locked(spawn);
        return auto_hud.dump();
    }
    std::filesystem::path catalog_path(const std::string& id, Clock::time_point deadline) {
        if (id.empty() || !refresh_catalog(deadline)) throw std::runtime_error("道具清单暂不可用");
        update_context();
        const auto entries = Json::parse(catalog);
        if (!current.valid || std::none_of(entries.begin(),entries.end(),[&](const auto& item) {
            return item["id"] == id && item["map"] == current.map_name && item["team"] == weapon::team_name(current.local_team);
        })) throw std::runtime_error("当前地图与阵营中没有此方案");
        const auto root = std::filesystem::canonical(std::filesystem::u8path(config.plans_root));
        const auto path = std::filesystem::canonical(root / std::filesystem::u8path(id));
        if (path.parent_path() != root || path.extension() != ".json") throw std::runtime_error("方案文件位置无效");
        return path;
    }
    std::pair<std::string,std::string> reference_resource(const std::string& id, const std::string& kind,
                                                        Clock::time_point deadline, const std::string& expected_revision = {}) {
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
    std::pair<int,std::string> select_plan(const std::string& body, Clock::time_point deadline) {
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
        if (!refresh_catalog(deadline)) return reject("道具清单暂不可用");
        update_context();
        if (!current.valid || current.local_team == weapon::Team::UNKNOWN ||
            document["generation"] != prefix + "-" + std::to_string(generation))
            return reject("地图或阵营已改变，请重新选择");
        const auto entries = Json::parse(catalog);
        const auto found = std::find_if(entries.begin(),entries.end(),[&](const auto& item) {
            return item["id"] == plan_id && item["map"] == current.map_name &&
                item["team"] == weapon::team_name(current.local_team);
        });
        if (found == entries.end()) return reject("当前地图与阵营中没有此方案");
        const auto path = catalog_path(plan_id,deadline).u8string();
        std::lock_guard lock(mutex);
        if (selection_state == "pending") return reject("正在载入方案，请稍候");
        if (selection_sequence == std::numeric_limits<std::uint64_t>::max()) return reject("方案选择序号已耗尽");
        selection_request = SelectionRequest{++selection_sequence,current.context_epoch,plan_id,
            std::string(path.begin(),path.end()),current.map_name,weapon::team_name(current.local_team),selection_context};
        selection_state = "pending"; selection_reason.clear(); selection_delivered = false;
        selection_deadline = Clock::now() + std::chrono::seconds(8);
        return {202,Json{{"state","pending"},{"request_id",std::to_string(selection_request->id)},
            {"plan_id",plan_id},{"generation",selection_context}}.dump()};
    }

    static bool plan_teleport_command(const std::filesystem::path& path,std::string& command) {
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
    std::filesystem::path plan_reference_path(const std::filesystem::path& plan_path) const {
        return plan_path.parent_path().parent_path() / "references" / plan_path.stem() / "reference.json";
    }
    bool reference_updated_since(const std::filesystem::path& path,
                                 std::optional<std::filesystem::file_time_type> before_time,
                                 std::uintmax_t before_size,Clock::time_point deadline) {
        while (!stopping && !batch_stopping && Clock::now() < deadline) {
            std::error_code error;
            if (std::filesystem::exists(path,error) && !error) {
                try {
                    std::ifstream input(path,std::ios::binary);
                    Json manifest; input >> manifest;
                    if (manifest.value("capture_complete",false)) return true;
                } catch (...) {}
                const auto time = std::filesystem::last_write_time(path,error);
                const auto size = std::filesystem::file_size(path,error);
                if (!error && (!before_time || time != *before_time || size != before_size)) return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        return false;
    }
    bool wait_selected_plan(const std::string& plan_id,Clock::time_point deadline) {
        while (!stopping && !batch_stopping && Clock::now() < deadline) {
            try {
                const auto value = Json::parse(selection_json(),nullptr,false);
                if (value.value("actual_plan_id",std::string{}) == plan_id) return true;
            } catch (...) {}
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        return false;
    }
    void batch_fail(const std::string& reason) {
        std::lock_guard lock(mutex);
        batch.error = reason;
        batch.running = false;
    }
    void batch_loop() noexcept {
        try {
            for (std::size_t index = 0; index < batch_queue.size(); ++index) {
                if (stopping || batch_stopping) break;
                const auto plan_id = batch_queue[index];
                {
                    std::lock_guard lock(mutex);
                    batch.current_plan = plan_id;
                    if (!batch.running) return;
                }
                const auto root = std::filesystem::canonical(std::filesystem::u8path(config.plans_root));
                const auto plan_path = std::filesystem::canonical(root / std::filesystem::u8path(plan_id));
                std::string command;
                if (!plan_teleport_command(plan_path,command)) {
                    batch_fail("方案缺少setpos/setang：" + plan_id); return;
                }
                const auto reference = plan_reference_path(plan_path);
                std::optional<std::filesystem::file_time_type> before_time;
                std::uintmax_t before_size = 0;
                std::error_code error;
                if (std::filesystem::exists(reference,error) && !error) {
                    before_time = std::filesystem::last_write_time(reference,error);
                    before_size = std::filesystem::file_size(reference,error);
                }
                std::string generation;
                {
                    std::lock_guard lock(mutex);
                    generation = selection_context;
                }
                const auto selection_body = Json{{"plan_id",plan_id},{"generation",generation}}.dump();
                const auto [code,result] = select_plan(selection_body,Clock::now() + std::chrono::seconds(3));
                if (code != 202) {
                    std::string reason = "选择方案失败";
                    try { reason = Json::parse(result).value("reason",reason); } catch (...) {}
                    batch_fail(reason + "：" + plan_id); return;
                }
                if (!wait_selected_plan(plan_id,Clock::now() + std::chrono::seconds(12))) {
                    batch_fail("等待方案载入超时：" + plan_id); return;
                }
                {
                    std::lock_guard lock(mutex);
                    if (stopping || batch_stopping || !batch.running) return;
                    teleport_request = TeleportRequest{++teleport_sequence,plan_id,command,true,Clock::now()};
                }
                if (!reference_updated_since(reference,before_time,before_size,
                    Clock::now() + std::chrono::seconds(30))) {
                    batch_fail("等待采集完成超时：" + plan_id); return;
                }
                std::lock_guard lock(mutex);
                ++batch.done;
            }
            std::lock_guard lock(mutex);
            batch.running = false;
            batch.current_plan.clear();
        } catch (const std::exception& error) {
            batch_fail(std::string("批量采集异常：") + error.what());
        }
    }
    std::pair<int,std::string> start_batch(Clock::time_point deadline) {
        update_context();
        if (!current.valid || current.local_team == weapon::Team::UNKNOWN)
            return {409,Json{{"ok",false},{"reason","GSI地图/阵营未就绪"}}.dump()};
        {
            std::lock_guard lock(mutex);
            if (batch.running) return {409,Json{{"ok",false},{"reason","已有批量采集在进行"}}.dump()};
        }
        if (!refresh_catalog(deadline))
            return {409,Json{{"ok",false},{"reason","道具清单不可用"}}.dump()};
        const auto entries = Json::parse(catalog);
        std::vector<std::string> queue;
        const auto root = std::filesystem::canonical(std::filesystem::u8path(config.plans_root));
        for (const auto& item : entries) {
            if (!item.is_object() || item.value("map",std::string{}) != current.map_name ||
                item.value("team",std::string{}) != weapon::team_name(current.local_team)) continue;
            const auto id = item.value("id",std::string{});
            if (id.empty()) continue;
            const auto plan_path = std::filesystem::canonical(root / std::filesystem::u8path(id));
            const auto reference = plan_reference_path(plan_path);
            bool complete = false;
            try {
                if (std::filesystem::exists(reference)) {
                    std::ifstream input(reference,std::ios::binary);
                    Json manifest; input >> manifest;
                    complete = manifest.value("capture_complete",false);
                }
            } catch (...) {}
            if (complete) continue;
            std::string command;
            if (!plan_teleport_command(plan_path,command)) continue;
            queue.push_back(id);
        }
        if (queue.empty())
            return {409,Json{{"ok",false},{"reason","当前地图/阵营没有待采集方案"}}.dump()};
        if (batch_worker.joinable()) batch_worker.join();
        {
            std::lock_guard lock(mutex);
            batch = {};
            batch.running = true;
            batch.total = queue.size();
            batch_queue = std::move(queue);
            batch_stopping.store(false);
        }
        const auto total = [&] { std::lock_guard lock(mutex); return batch.total; }();
        batch_worker = std::thread([this] { batch_loop(); });
        return {202,Json{{"ok",true},{"state","running"},{"total",total}}.dump()};
    }
    std::string batch_status_json() {
        std::lock_guard lock(mutex);
        return Json{{"running",batch.running},{"total",batch.total},{"done",batch.done},
            {"current_plan",batch.current_plan},{"error",batch.error}}.dump();
    }
    bool wait_socket(SOCKET socket, bool writing, Clock::time_point deadline) {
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
    std::string context_json() {
        update_context();
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(current.valid_until - Clock::now()).count();
        const bool valid = current.valid && remaining > 0;
        auto result = Json{{"valid",valid},{"map",valid ? current.map_name : std::string{}},
            {"team",valid && current.local_team != weapon::Team::UNKNOWN ? weapon::team_name(current.local_team) : ""},
            {"epoch",std::to_string(current.context_epoch)},{"generation",prefix + "-" + std::to_string(generation)},
            {"remaining_ms",valid ? std::min<std::int64_t>(remaining,10000) : 0},
            {"auto_switch_generation",auto_switch_generation.load(std::memory_order_relaxed)},
            {"cycle_station_generation",cycle_station_generation.load(std::memory_order_relaxed)}};
        if (radar) {
            try {
                const auto extra = Json::parse(radar->context_json(Clock::now()),nullptr,false);
                if (extra.is_object()) {
                    result["round_phase"] = extra.value("round_phase",std::string("unknown"));
                    result["radar_request"] = extra.contains("radar_request") ? extra["radar_request"] : Json(nullptr);
                    result["radar"] = extra.contains("radar") ? extra["radar"] : Json::object();
                }
            } catch (...) {}
        }
        if (gsi) {
            const auto weapon_snapshot = gsi->snapshot();
            result["inventory"] = weapon_snapshot.grenades;
            if (weapon_snapshot.state == weapon::WeaponState::ACTIVE && !weapon_snapshot.raw_name.empty()) {
                std::string utility;
                if (weapon_snapshot.raw_name == "weapon_smokegrenade") utility = "smoke";
                else if (weapon_snapshot.raw_name == "weapon_flashbang") utility = "flash";
                else if (weapon_snapshot.raw_name == "weapon_molotov" || weapon_snapshot.raw_name == "weapon_incgrenade") utility = "molotov";
                else if (weapon_snapshot.raw_name == "weapon_hegrenade") utility = "he";
                else if (weapon_snapshot.raw_name == "weapon_decoy") utility = "decoy";
                if (!utility.empty())
                    result["held_item"] = Json{{"raw",weapon_snapshot.raw_name},{"utility",utility},
                        {"state","active"},{"valid",weapon_snapshot.valid},
                        {"status",weapon::status_name(weapon_snapshot.status)}};
                const bool is_knife = weapon_snapshot.raw_name == "weapon_knife" ||
                    weapon_snapshot.raw_name == "weapon_knife_t" ||
                    weapon_snapshot.raw_name == "weapon_bayonet" ||
                    weapon_snapshot.raw_name.starts_with("weapon_knife_");
                const bool fresh = weapon_snapshot.identity_match && weapon_snapshot.player_playing &&
                    weapon_snapshot.status != weapon::Status::EXPIRED &&
                    weapon_snapshot.status != weapon::Status::UNAVAILABLE;
                result["held_weapon"] = Json{{"raw",weapon_snapshot.raw_name},
                    {"is_knife",is_knife},{"fresh",fresh},
                    {"status",weapon::status_name(weapon_snapshot.status)}};
            }
        }
        {
            std::lock_guard lock(mutex);
            if (teleport_request && Clock::now() - teleport_request->created >
                std::chrono::seconds(5)) teleport_request.reset();
            if (teleport_request) {
                result["teleport_request"] = {{"id",teleport_request->id},
                    {"plan_id",teleport_request->plan_id},
                    {"command",teleport_request->command},
                    {"capture",teleport_request->capture},
                    {"warmup",teleport_request->warmup}};
            } else result["teleport_request"] = Json(nullptr);
        }
        return result.dump();
    }
    std::string capture_context_json(Clock::time_point request_deadline, bool standing = false) {
        update_context();
        std::shared_ptr<const debug_session::Snapshot> selected;
        Clock::time_point received;
        std::uint64_t revision;
        bool available;
        std::string reason;
        {
            std::lock_guard lock(mutex);
            selected = capture_selection; received = capture_received; revision = capture_revision;
            available = capture_available; reason = capture_reason;
            if (standing ? capture_standing_conflict : capture_aim_conflict) {
                available = false;
                reason = std::string(standing ? "PgUp" : "PgDn") + "已被辅机控制快捷键占用，请先调整该绑定";
            }
        }
        Json result{{"ready",false},{"reason",""},{"map",""},{"team",""},{"generation",""},
            {"remaining_ms",0},{"plan_id",""},{"plan",Json::object()},{"plan_sha256",""}};
        try {
            const auto initial_generation = generation;
            const auto check = [&] {
                update_context();
                const auto now = Clock::now();
                if (stopping || now >= request_deadline) throw std::runtime_error("采集方案读取已停止或超时");
                if (!selected || received == Clock::time_point{} || now < received || now >= received + kCaptureHeartbeat)
                    throw std::runtime_error("辅机界面状态未就绪或已过期");
                if (!current.valid || current.local_team == weapon::Team::UNKNOWN || generation != initial_generation)
                    throw std::runtime_error("游戏地图或本地阵营未就绪");
                std::lock_guard lock(mutex);
                if (revision != capture_revision) throw std::runtime_error("采集期间当前方案或状态已改变");
            };
            check();
            if (!available) throw std::runtime_error(reason.empty() ? "辅机当前不允许制作采集" : reason);
            // physical记录上次任务种类，成功试投后仍可能为true；只拒绝在途输出与清理未知。
            if (selected->busy || selected->cleanup_unknown || selected->movement_recording ||
                selected->state == debug_session::State::RUNNING || selected->state == debug_session::State::STOPPING)
                throw std::runtime_error("请先结束当前运行或录制，再采集图片");
            if (!selected->movement_test_enabled || selected->movement_test_mode != debug_session::Mode::GRENADE_TEST)
                throw std::runtime_error("请先在辅机启用当前道具方案测试");
            if (selected->grenade_selected_path.empty() || !selected->grenade_current.is_object() ||
                selected->grenade_current != selected->grenade_baseline)
                throw std::runtime_error("当前道具尚未保存或存在未保存修改");
            const auto root = std::filesystem::canonical(std::filesystem::u8path(config.plans_root));
            const auto path = std::filesystem::u8path(selected->grenade_selected_path);
            if (path.extension() != ".json" || std::filesystem::is_symlink(path) ||
                std::filesystem::canonical(path).parent_path() != root ||
                std::filesystem::absolute(path).lexically_normal().parent_path() != root)
                throw std::runtime_error("当前道具不在正式方案库中");
            check();
            if (std::filesystem::file_size(path) > kMaximumCapturePlan) throw std::runtime_error("采集方案超过1MiB");
            std::ifstream input(path,std::ios::binary);
            if (!input) throw std::runtime_error("当前道具文件不可读");
            std::string bytes;
            while (input) {
                check();
                char buffer[16384];
                input.read(buffer,std::min<std::size_t>(sizeof(buffer),kMaximumCapturePlan - bytes.size() + 1));
                bytes.append(buffer,static_cast<std::size_t>(input.gcount()));
                if (bytes.size() > kMaximumCapturePlan) throw std::runtime_error("采集方案超过1MiB");
            }
            if (input.bad()) throw std::runtime_error("当前道具文件读取失败");
            std::vector<std::set<std::string>> keys;
            const auto plan = Json::parse(bytes,[&](int depth, Json::parse_event_t event, Json& value) {
                check();
                if (depth > 32) throw std::runtime_error("道具方案嵌套过深");
                if (event == Json::parse_event_t::object_start) keys.emplace_back();
                if (event == Json::parse_event_t::key && !keys.back().insert(value.get<std::string>()).second)
                    throw std::runtime_error("道具方案字段重复");
                if (event == Json::parse_event_t::object_end) keys.pop_back();
                return true;
            },true,true);
            movement::timeline::Plan parsed, expected;
            std::string error;
            if (!movement::timeline::parse_plan(plan,parsed,error) ||
                !movement::timeline::parse_plan(selected->grenade_current,expected,error) ||
                movement::timeline::plan_json(parsed) != movement::timeline::plan_json(expected))
                throw std::runtime_error("磁盘道具方案与已启用方案不一致，请重新载入");
            if (parsed.map != current.map_name || movement::timeline::plan_team(parsed) != weapon::team_name(current.local_team))
                throw std::runtime_error("当前方案与游戏地图或本地阵营不匹配");
            const auto name = path.filename().u8string();
            const std::string plan_id(name.begin(),name.end());
            if (plan_id.size() > 160 || plan_id.find_first_of("/\\:") != std::string::npos)
                throw std::runtime_error("当前方案文件名不能用于采集");
            const auto hash = sha256(bytes);
            check();
            const auto until = std::min(current.valid_until,received + kCaptureHeartbeat);
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(until - Clock::now()).count();
            if (remaining <= 0) throw std::runtime_error("采集上下文已经过期");
            result.update({{"ready",true},{"map",current.map_name},{"team",weapon::team_name(current.local_team)},
                {"remaining_ms",remaining},{"plan_id",plan_id},{"plan",plan},{"plan_sha256",hash}});
        } catch (const std::exception&) {
            // 错误正文不回传系统路径、原始JSON或配置；诊断只使用受控中文状态。
            try { throw; }
            catch (const std::filesystem::filesystem_error&) { result["reason"] = "当前方案文件不存在或不可读"; }
            catch (const Json::exception&) { result["reason"] = "当前方案文件格式无效"; }
            catch (const std::exception& error) { result["reason"] = error.what(); }
        }
        const auto next = std::make_tuple(revision,generation,result["ready"].get<bool>(),
            result["ready"].get<bool>() ? result["plan_sha256"].get<std::string>() : result["reason"].get<std::string>());
        if (!capture_identity || next != *capture_identity) {
            if (capture_generation == std::numeric_limits<std::uint64_t>::max()) throw std::runtime_error("采集代际已耗尽");
            ++capture_generation; capture_identity = next;
        }
        result["generation"] = prefix + "-capture-" + std::to_string(capture_generation);
        auto encoded = result.dump();
        if (encoded.size() > kMaximumResponse) return Json{{"ready",false},{"reason","采集方案响应超过大小限制"},
            {"map",""},{"team",""},{"generation",result["generation"]},{"remaining_ms",0},
            {"plan_id",""},{"plan",Json::object()},{"plan_sha256",""}}.dump();
        return encoded;
    }
    bool refresh_catalog(Clock::time_point request_deadline) {
        if (Clock::now() < next_catalog) return !catalog.empty();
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
            // 全量 by-map 采集期间大库基本静态；避免每次选择都重新解析约 3800 个文件，
            // 小库仍保留原有的 2 秒编辑可见性。
            next_catalog = Clock::now() +
                (entries.size() > 512 ? std::chrono::seconds(30) : std::chrono::seconds(2));
            std::lock_guard lock(mutex); state.error.clear();
            return true;
        } catch (const std::exception& error) {
            catalog.clear();
            std::lock_guard lock(mutex); state.error = "道具清单读取失败：" + std::string(error.what());
            if (!stopping) LOG_WARN("grenade_web", "{}", state.error);
            return false;
        }
    }
    void respond(SOCKET client, int status, std::string_view content_type, std::string_view body,
                 Clock::time_point deadline, std::string_view cache_control = "no-store",
                 bool keep_alive = false) {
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
    static bool request_wants_keep_alive(std::string_view request) noexcept {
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
    bool handle(SOCKET client) {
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
                if (target == "/align-grenade.json") {
                    try {
                        const auto document = Json::parse(body,nullptr,false);
                        const std::string plan_id = (document.is_object() && document.contains("plan_id") &&
                            document["plan_id"].is_string()) ? document["plan_id"].get<std::string>() : std::string{};
                        const bool valid_id = !plan_id.empty() && plan_id.size() <= 200 &&
                            plan_id.ends_with(".json") &&
                            plan_id.find_first_of("/\\\r\n") == std::string::npos &&
                            plan_id.find("..") == std::string::npos;
                        if (!valid_id) {
                            respond(client,200,"application/json; charset=utf-8",
                                Json{{"ok",false},{"queued",false},{"fallback_obs_mouse",true},
                                    {"reason","方案ID无效"}}.dump(),deadline);
                            return false;
                        }
                        bool can_visual_align = false;
                        std::string reason = "辅机未就绪或缺少瞄点图";
                        {
                            std::lock_guard lock(mutex);
                            const bool fresh_hb = capture_received != Clock::time_point{} &&
                                (Clock::now() - capture_received) < std::chrono::seconds(2);
                            const bool plan_loaded = capture_selection &&
                                !capture_selection->grenade_selected_path.empty() &&
                                std::filesystem::u8path(capture_selection->grenade_selected_path).filename().u8string() ==
                                    std::filesystem::u8path(plan_id).u8string();
                            if (fresh_hb && capture_available && plan_loaded) {
                                const auto plan_path = std::filesystem::u8path(capture_selection->grenade_selected_path);
                                const auto aim_png = plan_path.parent_path().parent_path() / "references" /
                                    plan_path.stem() / "aim.png";
                                std::error_code ec;
                                if (std::filesystem::is_regular_file(aim_png, ec)) {
                                    pending_align_plan_id = plan_id;
                                    can_visual_align = true;
                                    reason.clear();
                                } else {
                                    reason = "该方案未采集 aim.png，转由 OBS 粗转视角";
                                }
                            } else if (!fresh_hb || !capture_available) {
                                reason = capture_reason.empty() ? "辅机道具视觉对齐当前不可用" : capture_reason;
                            } else {
                                reason = "方案尚未加载完成";
                            }
                        }
                        respond(client,200,"application/json; charset=utf-8",
                            Json{{"ok",can_visual_align},{"queued",can_visual_align},
                                {"fallback_obs_mouse",!can_visual_align},{"reason",reason}}.dump(),deadline);
                    } catch (const std::exception& error) {
                        respond(client,200,"application/json; charset=utf-8",
                            Json{{"ok",false},{"queued",false},{"fallback_obs_mouse",true},
                                {"reason",error.what()}}.dump(),deadline);
                    }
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
                        const bool async_mode = (metadata.request_id == 0 && query_value(target,"async") == "1");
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
                                if (!value.contains("x") || !value.contains("y") ||
                                    !value["x"].is_number() || !value["y"].is_number()) return false;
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
                            document.contains("point2") &&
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
                if (refresh_catalog(deadline)) respond(client,200,"application/json; charset=utf-8",catalog,deadline);
                else respond(client,503,"text/plain; charset=utf-8","道具清单读取失败",deadline);
            } else respond(client,404,"text/plain; charset=utf-8","页面不存在",deadline);
            return false;
        }
        return false;
    }
    void run() noexcept {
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
};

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
        if (impl_->radar) impl_->radar->start_async_worker();
        impl_->prefix = std::to_string(GetCurrentProcessId()) + "-" + std::to_string(++service_sequence) + "-" +
            std::to_string(Clock::now().time_since_epoch().count());
        impl_->identity.reset(); impl_->generation = 0; impl_->catalog.clear(); impl_->next_catalog = {};
        impl_->auto_switch_generation.store(0,std::memory_order_relaxed);
    impl_->cycle_station_generation.store(0,std::memory_order_relaxed);
    impl_->pending_align_plan_id.reset();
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
std::optional<std::string> Server::poll_align_request() noexcept {
    try {
        std::lock_guard lock(impl_->mutex);
        if (!impl_->pending_align_plan_id) return {};
        auto result = std::move(*impl_->pending_align_plan_id);
        impl_->pending_align_plan_id.reset();
        return result;
    } catch (...) { return {}; }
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
std::optional<SelectionRequest> Server::poll_selection() noexcept {
    try {
        std::lock_guard lock(impl_->mutex);
        if (impl_->selection_state != "pending" || impl_->selection_delivered ||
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
}
