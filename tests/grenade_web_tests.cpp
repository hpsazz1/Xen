#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <WinSock2.h>
#include <WS2tcpip.h>
#include <bcrypt.h>
#include <psapi.h>
#include <tlhelp32.h>
#ifdef ERROR
#undef ERROR
#endif
#include "grenade_web/server.h"
#include "weapon/weapon.h"
#include "movement/timeline.h"
#include "debug_session/debug_session.h"
#include "radar/service.h"
#include "radar/detector.h"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string_view>
#include <thread>
#include <array>
#include <vector>
#include <opencv2/imgcodecs.hpp>

namespace {
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
int failures = 0;
void expect(bool condition, const char* message) {
    if (!condition) { ++failures; std::cerr << "[失败] " << message << '\n'; }
}
struct Winsock {
    bool ready = false;
    Winsock() { WSADATA data{}; ready = WSAStartup(MAKEWORD(2,2),&data) == 0; }
    ~Winsock() { if (ready) WSACleanup(); }
};
struct Socket {
    SOCKET value = INVALID_SOCKET;
    ~Socket() { if (value != INVALID_SOCKET) closesocket(value); }
};
SOCKET connect_to(std::uint16_t port) {
    const auto value = socket(AF_INET,SOCK_STREAM,IPPROTO_TCP);
    sockaddr_in address{}; address.sin_family = AF_INET; address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (value == INVALID_SOCKET || connect(value,reinterpret_cast<sockaddr*>(&address),sizeof(address)) != 0) {
        if (value != INVALID_SOCKET) closesocket(value);
        return INVALID_SOCKET;
    }
    DWORD timeout = 2500;
    setsockopt(value,SOL_SOCKET,SO_RCVTIMEO,reinterpret_cast<const char*>(&timeout),sizeof(timeout));
    setsockopt(value,SOL_SOCKET,SO_SNDTIMEO,reinterpret_cast<const char*>(&timeout),sizeof(timeout));
    return value;
}
std::uint16_t unused_port() {
    Socket reservation{socket(AF_INET,SOCK_STREAM,IPPROTO_TCP)};
    sockaddr_in address{}; address.sin_family = AF_INET; address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (reservation.value == INVALID_SOCKET || bind(reservation.value,reinterpret_cast<sockaddr*>(&address),sizeof(address)) != 0) return 0;
    int size = sizeof(address);
    if (getsockname(reservation.value,reinterpret_cast<sockaddr*>(&address),&size) != 0) return 0;
    return ntohs(address.sin_port);
}
struct Response {
    int status = 0;
    std::string headers, body;
    Json json() const { return Json::parse(body,nullptr,false); }
};
Response http_exchange(std::uint16_t port, const std::string& request) {
    Socket client{connect_to(port)};
    if (client.value == INVALID_SOCKET) return {};
    std::size_t sent = 0;
    while (sent < request.size()) {
        const auto count = send(client.value,request.data() + sent,static_cast<int>(request.size() - sent),0);
        if (count <= 0) return {};
        sent += static_cast<std::size_t>(count);
    }
    std::string raw;
    std::size_t expected_bytes = 0;
    for (;;) {
        char bytes[8192];
        const auto count = recv(client.value,bytes,sizeof(bytes),0);
        if (count == 0) break;
        if (count < 0 || raw.size() + count > 2 * 1024 * 1024) return {};
        raw.append(bytes,static_cast<std::size_t>(count));
        if (!expected_bytes) {
            const auto boundary = raw.find("\r\n\r\n");
            if (boundary != std::string::npos) {
                const auto field = raw.find("\r\nContent-Length: ");
                if (field == std::string::npos || field >= boundary) return {};
                const auto begin = field + std::string_view("\r\nContent-Length: ").size();
                const auto end = raw.find("\r\n",begin);
                std::size_t length = 0;
                const auto parsed = std::from_chars(raw.data()+begin,raw.data()+end,length);
                if (parsed.ec != std::errc{} || parsed.ptr != raw.data()+end ||
                    length > 2 * 1024 * 1024 - boundary - 4) return {};
                expected_bytes = boundary + 4 + length;
            }
        }
        // 服务端拒绝超长请求后可因未消费正文而reset；完整响应以Content-Length为界，不等待EOF。
        if (expected_bytes && raw.size() >= expected_bytes) break;
    }
    if (!expected_bytes || raw.size() != expected_bytes) return {};
    const auto boundary = raw.find("\r\n\r\n");
    if (boundary == std::string::npos || !raw.starts_with("HTTP/1.1 ")) return {};
    Response response;
    const auto result = std::from_chars(raw.data()+9,raw.data()+12,response.status);
    if (result.ec != std::errc{}) return {};
    response.headers = raw.substr(0,boundary);
    response.body = raw.substr(boundary+4);
    return response;
}
Response get(std::uint16_t port, const std::string& target) {
    return http_exchange(port,"GET " + target + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
}
Response select_plan(std::uint16_t port, const std::string& plan_id, const std::string& generation) {
    const auto body=Json{{"plan_id",plan_id},{"generation",generation}}.dump();
    return http_exchange(port,"POST /select.json HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: " +
        std::to_string(body.size()) + "\r\n\r\n" + body);
}
Response post_video_sync(std::uint16_t port, const Json& document) {
    const auto body = document.dump();
    return http_exchange(port,"POST /sync-marker.json HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: " +
        std::to_string(body.size()) + "\r\n\r\n" + body);
}
Response post_json(std::uint16_t port, const std::string& target, const Json& document) {
    const auto body = document.dump();
    return http_exchange(port,"POST " + target + " HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: " +
        std::to_string(body.size()) + "\r\n\r\n" + body);
}
Response post_radar_frame(std::uint16_t port, const std::string& query, const std::string& bytes) {
    return http_exchange(port,"POST /radar/frame" + query + " HTTP/1.1\r\nHost: localhost\r\nContent-Type: image/jpeg\r\nContent-Length: " +
        std::to_string(bytes.size()) + "\r\n\r\n" + bytes);
}
Json video_sync_paint(const std::string& marker_id) {
    // 合成主机纪元故意超过2^53；经真实HTTP路由验证整数先做差的映射精度。
    constexpr std::int64_t sent = 288230376151711747;
    return {{"schema",1},{"stage","paint"},{"marker_id",marker_id},{"source_session","source-test-1"},
        {"duration_ms",2000},{"source_paint_begin_steady_ns",std::to_string(sent - 2000000)},
        {"source_paint_end_steady_ns",std::to_string(sent - 1000000)},
        {"source_paint_system_unix_ns","1793000000000000000"},{"source_send_steady_ns",std::to_string(sent)},
        {"source_send_system_unix_ns","1793000000002000000"}};
}
Json video_sync_receipt(const Json& paint, const Json& reply, std::int64_t network_round_trip = 3000001) {
    auto result = paint; result["stage"] = "receipt";
    const auto send = std::stoll(paint["source_send_steady_ns"].get<std::string>());
    const auto received = std::stoll(reply["aux_received_steady_ns"].get<std::string>());
    const auto replied = std::stoll(reply["aux_replied_steady_ns"].get<std::string>());
    result["source_reply_received_steady_ns"] = std::to_string(send + (replied - received) + network_round_trip);
    result["aux_received_steady_ns"] = reply["aux_received_steady_ns"];
    result["aux_replied_steady_ns"] = reply["aux_replied_steady_ns"];
    return result;
}
std::string image_hash(const std::filesystem::path& path) {
    std::ifstream file(path,std::ios::binary);
    const std::string bytes{std::istreambuf_iterator<char>(file),std::istreambuf_iterator<char>()};
    BCRYPT_ALG_HANDLE algorithm=nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithm,BCRYPT_SHA256_ALGORITHM,nullptr,0)<0) throw std::runtime_error("测试摘要创建失败");
    std::array<unsigned char,32> digest{};
    const auto status=BCryptHash(algorithm,nullptr,0,reinterpret_cast<PUCHAR>(const_cast<char*>(bytes.data())),
        static_cast<ULONG>(bytes.size()),digest.data(),static_cast<ULONG>(digest.size()));
    BCryptCloseAlgorithmProvider(algorithm,0);
    if (status<0) throw std::runtime_error("测试摘要计算失败");
    std::string result;
    for (const auto byte:digest) {result+="0123456789abcdef"[byte>>4];result+="0123456789abcdef"[byte&15];}
    return result;
}
std::uint64_t utc_seconds() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
}
bool post_context(std::uint16_t port, std::uint64_t timestamp, const std::string& map,
                  const std::string& team, bool local = true, int health = 100) {
    const Json document = {{"provider",{{"appid",730},{"steamid","76561198000000000"},{"timestamp",timestamp}}},
        {"map",{{"name",map},{"phase","live"}}},
        {"player",{{"steamid",local ? "76561198000000000" : "76561198000000001"},{"activity","playing"},
            {"team",team},{"state",{{"health",health}}},
            {"weapons",{{"weapon_0",{{"name","weapon_smokegrenade"},{"type","Grenade"},{"state","active"}}}}}}}};
    const auto body = document.dump();
    return http_exchange(port,"POST / HTTP/1.1\r\nContent-Type: application/json\r\nContent-Length: " +
        std::to_string(body.size()) + "\r\n\r\n" + body).status == 200;
}
bool post_freezetime(std::uint16_t port, const std::string& map, const std::string& team) {
    const auto timestamp = utc_seconds() + 7;
    const Json document = {{"provider",{{"appid",730},{"steamid","76561198000000000"},{"timestamp",timestamp}}},
        {"map",{{"name",map},{"phase","live"}}},{"round",{{"phase","freezetime"}}},
        {"player",{{"steamid","76561198000000000"},{"activity","playing"},{"team",team},
            {"state",{{"health",100}}},
            {"weapons",{{"weapon_0",{{"name","weapon_smokegrenade"},{"type","Grenade"},{"state","active"}}}}}}}};
    const auto body = document.dump();
    return http_exchange(port,"POST / HTTP/1.1\r\nContent-Type: application/json\r\nContent-Length: " +
        std::to_string(body.size()) + "\r\n\r\n" + body).status == 200;
}
std::string utf8(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return {value.begin(),value.end()};
}
void write_plan(const std::filesystem::path& path, const std::string& name, const std::string& map) {
    movement::timeline::Plan plan;
    plan.name = name; plan.map = map; plan.voice_command = "";
    plan.actions = {{movement::timeline::ActionKind::KEY,movement::timeline::Key::SPACE,0,100,25}};
    std::ofstream file(path,std::ios::binary);
    file << movement::timeline::plan_json(plan).dump();
    if (!file) throw std::runtime_error("测试方案写入失败");
}
void selection_tests(const std::filesystem::path& root) {
    const auto base=root/"mobile-selection", plans=base/"plans", resources=base/"references"/"t";
    std::filesystem::create_directories(plans); std::filesystem::create_directories(resources);
    const auto path=plans/"t.json";
    write_plan(path,"T1 VIP烟","de_mirage");
    write_plan(plans/"ct.json","CT1 B烟","de_mirage");
    Json plan; {std::ifstream file(path);file>>plan;}
    plan["name_zh"] = "T1 VIP烟 中文";
    plan["recommended_throw_time"] = "1:11";
    { std::ofstream file(path); file << plan.dump(); }
    cv::imwrite((resources/"standing.png").string(),cv::Mat(360,640,CV_8UC3,cv::Scalar(10,20,30)));
    cv::imwrite((resources/"aim.png").string(),cv::Mat(320,320,CV_8UC3,cv::Scalar(30,20,10)));
    Json reference{{"schema_version",1},{"plan_id","t.json"},{"reference_id","t"},{"manual_throw_verified",true},
        {"plan",plan},{"standing_image","standing.png"},{"aim_image","aim.png"},{"standing_note","站在T1"},
        {"standing_marker",{{"x",0.2},{"y",0.4},{"label","T1"}}},
        {"geometry",{{"source_width",320},{"source_height",320},{"roi_x",0},{"roi_y",0},
            {"roi_width",320},{"roi_height",320},{"scale_x",1},{"scale_y",1}}},
        {"image_sha256",{{"standing_image",image_hash(resources/"standing.png")},{"aim_image",image_hash(resources/"aim.png")}}}};
    {std::ofstream file(resources/"reference.json");file<<reference.dump();}
    auto gsi=std::make_shared<weapon::GsiReceiver>();
    weapon::GsiConfig gsi_config;gsi_config.enabled=true;gsi_config.port=unused_port();gsi_config.ttl_ms=3000;
    expect(gsi->start(gsi_config),"手机选择夹具启动共享GSI");
    grenade_web::Server server;grenade_web::Config config;config.bind_address="127.0.0.1";config.port=0;config.plans_root=utf8(plans);
    expect(server.start(config,gsi),"手机选择使用生产HTTP服务");const auto port=server.snapshot().port;
    const auto timestamp=utc_seconds();
    expect(post_context(gsi_config.port,timestamp,"de_mirage","T"),"手机选择建立T阵营");
    const auto generation=get(port,"/context.json").json().value("generation",std::string{});
    const auto auto_switch_before=get(port,"/context.json").json().value("auto_switch_generation",0ull);
    server.request_auto_select();
    const auto auto_switch_after=get(port,"/context.json").json().value("auto_switch_generation",0ull);
    expect(auto_switch_after==auto_switch_before+1,
        "游戏内切换自动推荐请求必须递增页面轮询代际");
    expect(select_plan(port,"../t.json",generation).status==409 && select_plan(port,"ct.json",generation).status==409,
        "选择不能跳目录或串阵营");
    const auto pending=select_plan(port,"t.json",generation);
    expect(pending.status==202 && pending.json().value("state",std::string{})=="pending","HTTP提交只进入待处理，不冒称选中");
    const auto request=server.poll_selection();
    expect(request && request->plan_id=="t.json" && std::filesystem::u8path(request->plan_path)==path &&
        server.selection_current(*request) && !server.poll_selection(),"App只收到一次可信库路径请求");
    expect(select_plan(port,"t.json",generation).status==409,"在途请求不排队");
    debug_session::Snapshot selected;selected.movement_test_enabled=true;selected.movement_test_mode=debug_session::Mode::GRENADE_TEST;
    selected.grenade_selected_path=utf8(path);selected.grenade_current=plan;selected.grenade_baseline=plan;
    selected.grenade_guidance_state="selected";selected.grenade_guidance_plan_id="t.json";selected.grenade_guidance_message="请按站位图定位";
    if (request) server.finish_selection(*request,std::make_shared<const debug_session::Snapshot>(selected));
    const auto completed=get(port,"/selection.json").json();
    expect(completed.value("state",std::string{})=="selected" && completed.value("actual_plan_id",std::string{})=="t.json" &&
        completed["guidance"]["state"]=="selected","成功回执原子带回实际方案与引导，不等待下一帧心跳");
    {
        Json transmittable = plan;
        transmittable["notes"] = "setpos 0 0 0; setang 0 0 0";
        { std::ofstream file(path); file << transmittable.dump(); }
        const auto teleport = post_json(port,"/teleport.json",{{"plan_id","t.json"},{"capture",false}});
        expect(teleport.status==200 && teleport.json().value("state",std::string{})=="pending",
            "传送请求必须在成功响应前释放服务锁，不能因响应内更新状态而报409");
        const auto request = get(port,"/context.json").json().value("teleport_request",Json(nullptr));
        expect(request.is_object() && request.value("plan_id",std::string{})=="t.json",
            "传送请求必须进入context等待App消费");
        expect(request.is_object() && request.value("capture",true)==false,
            "验证传送可不触发采集");
        expect(request.is_object() && request.value("warmup",std::string{}).empty() &&
            request.value("command",std::string{})=="setpos 0.000 0.000 0.000; setang 0.000 0.000 0.000",
            "一键传送直接执行setpos/setang，不每次重开热身");
        if (request.is_object()) {
            const auto ack = post_json(port,"/teleport/ack.json",{{"id",request.value("id",std::uint64_t{0})}});
            expect(ack.status==200 && ack.json().value("ok",false)==true,
                "传送回执必须直接返回200");
        }
        { std::ofstream file(path); file << plan.dump(); }
    }
    {
        const auto keep = post_json(port,"/marks.json",{{"plan_id","t.json"},{"mark","keep"},
            {"name","T1 VIP烟"},{"name_zh","T1 VIP烟 中文"},{"map","de_mirage"},{"team","T"}});
        expect(keep.status==200 && keep.json()["marks"]["t.json"]["mark"]=="keep" &&
            keep.json()["marks"]["t.json"]["name_zh"]=="T1 VIP烟 中文",
            "人工复核标记保留中文名与元数据");
        const auto inaccurate = post_json(port,"/marks.json",{{"plan_id","t.json"},{"mark","inaccurate"}});
        expect(inaccurate.status==200 && inaccurate.json()["marks"]["t.json"]["mark"]=="inaccurate",
            "同一方案可改为投掷不准确");
        const auto marks = get(port,"/marks.json").json();
        expect(marks["marks"]["t.json"]["mark"]=="inaccurate","复核标记从磁盘回读");
        expect(post_json(port,"/marks.json",{{"plan_id","t.json"},{"mark","unknown"}}).status==409 &&
            post_json(port,"/marks.json",{{"plan_id","../t.json"},{"mark","remove"}}).status==409,
            "复核标记拒绝未知选项和路径式方案ID");
        const auto clear = post_json(port,"/marks.json",{{"plan_id","t.json"},{"mark",""}});
        expect(clear.status==200 && !clear.json()["marks"].contains("t.json"),
            "再次操作可清除方案复核标记");
    }
    {
        const auto save = post_json(port,"/name-corrections.json",{{"map","de_mirage"},{"team","T"},
            {"mode","station"},{"group_key","T垃圾桶左"},{"label","测试纠错名"}});
        expect(save.status==200 && save.json()["corrections"].size()==1,
            "验证时可保存站点中文名纠错");
        const auto fixes = get(port,"/name-corrections.json").json();
        const std::string fix_key = "de_mirage\x1fT\x1fstation\x1fT垃圾桶左";
        expect(fixes["corrections"].size()==1 && fixes["corrections"].contains(fix_key) &&
            fixes["corrections"][fix_key].value("label",std::string{})=="测试纠错名",
            "中文名纠错从磁盘回读");
        expect(post_json(port,"/name-corrections.json",{{"map","de_mirage"},{"team","T"},
            {"mode","wrong"},{"group_key","x"},{"label","坏"}}).status==409,
            "中文名纠错拒绝未知模式");
        const auto clear = post_json(port,"/name-corrections.json",{{"map","de_mirage"},{"team","T"},
            {"mode","station"},{"group_key","T垃圾桶左"},{"label",""}});
        expect(clear.status==200 && clear.json()["corrections"].empty(),
            "中文名纠错可恢复默认");
    }
    {
        // 实录 17:05:29.291 已投掷，29.990 旧客户端又请求同一方案，30.145 曾进入新会话。
        // 让资源、心跳与输入许可保持可用，验证迟到请求和 HUD 重发都没有动作入口。
        for (const auto* state : {"hidden","failed","selected"}) {
            auto current=selected;
            current.grenade_guidance_state=state;
            if (std::string_view(state)=="selected") current.grenade_selected_path=utf8(plans/"ct.json");
            server.publish_capture(std::make_shared<const debug_session::Snapshot>(current),AppConfig{},true);
            for (int repeat=0;repeat!=2;++repeat) {
                const auto late=post_json(port,"/align-grenade.json",{{"plan_id","t.json"}});
                expect(late.status==405,"旧到位请求不能启动精对");
                const auto hud=post_json(port,"/auto-hud.json",{{"matched",true},{"auto_selected",true},
                    {"position_matched",true},{"has_target_angles",true},{"target_yaw",61.0},
                    {"target_pitch",-42.0},{"auto_walk_range",200},{"plan_id","t.json"}});
                expect(hud.status==200 && !hud.json().contains("target_yaw") &&
                    !hud.json().contains("target_pitch") && !hud.json().contains("auto_walk_range") &&
                    !server.poll_selection(),"重复 HUD 刷新只能显示，不能排队或回传走位转向指令");
            }
        }
        server.publish_capture(std::make_shared<const debug_session::Snapshot>(selected),AppConfig{},true);
        const auto fill = post_json(port,"/auto-hud.json",{{"matched",true},{"auto_selected",true},
            {"auto_walk_range",42.5},{"spawn",true},
            {"station","A小箱子里侧"},{"coordinate","489.97, 1943.97, 96.03"},{"held","烟雾弹"},
            {"plan","Dust 2 A Boost 过点烟雾弹（A Short 投）"},{"plan_id","t.json"}});
        expect(fill.status==200 && fill.json()["matched"]==true &&
            fill.json()["auto_selected"]==true && fill.json()["auto_recommended"]==true &&
            !fill.json().contains("auto_walk_range") && fill.json()["spawn"]==true,
            "自动点位 HUD 可写入，丢弃旧走位范围");
        const auto read = get(port,"/auto-hud.json").json();
        expect(read["station"]=="A小箱子里侧" && read["held"]=="烟雾弹" &&
            read["plan"]=="Dust 2 A Boost 过点烟雾弹（A Short 投）" &&
            read["auto_selected"]==true && read["auto_recommended"]==true &&
            !read.contains("auto_walk_range") && read["spawn"]==true,
            "自动点位 HUD 仅回读推荐和出生标记");
        const auto pending_hud = post_json(port,"/auto-hud.json",{{"matched",true},{"spawn",true},
            {"position_pending",true},{"position_matched",true},{"plan_id","t.json"}});
        const auto waiting = get(port,"/auto-hud.json").json();
        expect(pending_hud.status==200 && waiting.value("position_pending",false) &&
            !waiting.value("position_matched",true),"出生号位待精修时 HUD 不得宣称到位");
        const auto fixed = post_json(port,"/auto-hud.json",{{"matched",true},{"spawn",true},
            {"confirmed_spawn","T1"},{"position_distance",nullptr},{"position_matched",true},{"plan_id","t.json"}});
        expect(fixed.status==200 && fixed.json().value("confirmed_spawn","")=="T1" &&
            fixed.json().at("position_distance").is_null() && fixed.json().value("position_matched",false),
            "确认站位可用且无实测距离，不能显示零距离");
        const auto empty = post_json(port,"/auto-hud.json",{{"matched",false},{"held",""},
            {"station",""},{"coordinate",""},{"target_item",""},{"plan",""},{"plan_id",""}});
        expect(empty.status==200 && empty.json()["matched"]==false &&
            empty.json()["station"]=="" && empty.json()["plan"]=="" &&
            !empty.json().contains("auto_walk_range") && empty.json()["spawn"]==false,
            "自动点位 HUD 未匹配置空并重置出生点标记");
        const auto hud = get(port,"/auto-hud");
        expect(hud.status==200 &&
            hud.body.find("自动瞄点")!=std::string::npos &&
            hud.body.find("位置匹配")!=std::string::npos &&
            hud.body.find("还差")!=std::string::npos &&
            hud.body.find("目标站位")==std::string::npos &&
            hud.body.find("已自动选中")==std::string::npos,
            "自动 HUD 已移除重复站位/已选中文字，位置距离与还差并入自动瞄点");
    }
    for (const auto* previous_state:{"hidden","aligned"}) {
        selected.grenade_guidance_state=previous_state;
        server.publish_capture(std::make_shared<const debug_session::Snapshot>(selected),AppConfig{},true);
        expect(select_plan(port,"t.json",generation).status==202,"允许人工重选同一方案");
        const auto repeated=server.poll_selection();
        selected.grenade_guidance_state="selected";
        if(repeated)server.finish_selection(*repeated,std::make_shared<const debug_session::Snapshot>(selected));
        const auto reselection=get(port,"/selection.json").json();
        expect(repeated && reselection.value("request_id",std::string{})==std::to_string(repeated->id) &&
            reselection.value("state",std::string{})=="selected" && reselection["guidance"]["state"]=="selected",
            "同方案重选回执不能夹带上次隐藏或对齐状态");
    }
    selected.grenade_guidance_state="aligning";selected.grenade_guidance_message="正在对齐";
    server.publish_capture(std::make_shared<const debug_session::Snapshot>(selected),AppConfig{},true);
    const auto guidance=get(port,"/selection.json").json();
    expect(guidance.value("actual_plan_id",std::string{})=="t.json" && guidance["guidance"]["state"]=="aligning",
        "手机读取实际Session选择和对齐状态，不需要主机GUI");
    const auto info=get(port,"/reference.json?plan_id=t.json");
    expect(info.status==200 && info.json().value("spawn_map","")=="de_mirage" &&
        info.json().value("spawn_team","")=="T" && !info.json().value("shared_spawn",true),
        "固定出生方案给浮窗发布总图身份，保留独立站位图的来源");
    expect(info.status==200 && info.json().value("standing_width",0)==640 && info.json()["geometry"]["source_width"]==320 &&
        info.json()["standing_marker"]["x"]==0.2 && info.json().value("name_zh",std::string{})=="T1 VIP烟 中文" &&
        info.json().value("recommended_throw_time",std::string{})=="1:11",
        "参考图复用生产契约，站位与瞄点尺寸独立且输出中文名和推荐投掷时间");
    expect(get(port,"/reference/standing.png?plan_id=t.json").headers.find("Content-Type: image/png")!=std::string::npos &&
        get(port,"/reference/aim.png?plan_id=t.json&revision="+info.json().value("revision",std::string{})).status==200,
        "双图固定入口返回PNG并支持版本参数");
    const auto preview=get(port,"/reference/aim-preview.jpg?plan_id=t.json&revision="+
        info.json().value("revision",std::string{}));
    expect(preview.status==200 && preview.headers.find("Content-Type: image/jpeg")!=std::string::npos &&
        preview.headers.find("private, max-age=31536000, immutable")!=std::string::npos &&
        preview.body.size()>4 && static_cast<unsigned char>(preview.body[0])==0xFF &&
        static_cast<unsigned char>(preview.body[1])==0xD8,
        "OBS瞄点卡片预览返回小尺寸JPEG并按修订号允许浏览器缓存");
    reference["standing_note"]="新采集站位";
    {std::ofstream file(resources/"reference.json");file<<reference.dump();}
    const auto refreshed=get(port,"/reference.json?plan_id=t.json").json();
    expect(refreshed.value("revision",std::string{})!=info.json().value("revision",std::string{}) &&
        refreshed.value("standing_note",std::string{})=="新采集站位","F10替换资源后轮询发现新版，无需重新选择方案");
    {
        auto with_tactics = plan;
        with_tactics["tactics"] = "封死中路后协同进A，下包后转守A二楼。";
        {std::ofstream file(plans/"t.json"); file<<with_tactics.dump();}
        const auto tactic_ref = get(port,"/reference.json?plan_id=t.json");
        expect(tactic_ref.status==200 && tactic_ref.json().value("tactics",std::string{})=="封死中路后协同进A，下包后转守A二楼。",
            "方案补充后续打法后/reference.json立即返回且不破坏旧瞄点图");
        {std::ofstream file(plans/"t.json"); file<<plan.dump();}
    }
    expect(get(port,"/reference/aim.png?plan_id=t.json&revision="+info.json().value("revision",std::string{})).status==404 &&
        get(port,"/reference/aim.png?plan_id=t.json&revision="+refreshed.value("revision",std::string{})).status==200 &&
        get(port,"/reference/aim-preview.jpg?plan_id=t.json&revision="+info.json().value("revision",std::string{})).status==404 &&
        get(port,"/reference/aim-preview.jpg?plan_id=t.json&revision="+refreshed.value("revision",std::string{})).status==200,
        "图片、预览与标记使用同一资源版本，旧版本地址不返回新图");
    expect(get(port,"/reference.json?plan_id=%2e%2e%2ft.json").status==404 &&
        get(port,"/reference/config.ini?plan_id=t.json").status==404,"参考图片路由不能读任意路径");
    auto single=reference; single.erase("aim_image"); single.erase("geometry");
    single["image_sha256"].erase("aim_image"); single["capture_complete"]=false; single["manual_throw_verified"]=false;
    {std::ofstream file(resources/"reference.json");file<<single.dump();}
    const auto standing_only=get(port,"/reference.json?plan_id=t.json");
    expect(standing_only.status==200 && standing_only.json().value("standing_ready",false) &&
        !standing_only.json().value("aim_ready",true) && !standing_only.json().contains("geometry") &&
        get(port,"/reference/standing.png?plan_id=t.json").status==200 &&
        get(port,"/reference/aim.png?plan_id=t.json").status==404,
        "F9单独首采立即显示站位，不把残留瞄点作为本次资源");
    single=reference; single.erase("standing_image"); single.erase("standing_marker");
    single["image_sha256"].erase("standing_image"); single["capture_complete"]=false;
    {std::ofstream file(resources/"reference.json");file<<single.dump();}
    const auto aim_only=get(port,"/reference.json?plan_id=t.json");
    expect(aim_only.status==200 && aim_only.json().value("aim_ready",false) &&
        !aim_only.json().value("standing_ready",true) && get(port,"/reference/aim.png?plan_id=t.json").status==200 &&
        get(port,"/reference/standing.png?plan_id=t.json").status==404,
        "F10单独首采立即显示瞄点，不要求先按F9");
    {std::ofstream file(resources/"reference.json");file<<reference.dump();}
    {std::ofstream file(resources/"aim.png",std::ios::app|std::ios::binary);file<<'x';}
    expect(get(port,"/reference/aim.png?plan_id=t.json").status==404,"原图变化不得继续显示未核对旧资源");
    expect(select_plan(port,"t.json",generation).status==202,"前次完成后接受新选择");
    const auto old=server.poll_selection();
    expect(post_context(gsi_config.port,timestamp+1,"de_mirage","CT"),"在途选择时换边");
    expect(old && !server.selection_current(*old),"App提交前立即观察GSI换边");
    get(port,"/context.json");
    if(old)server.finish_selection(*old,std::make_shared<const debug_session::Snapshot>(selected));
    expect(get(port,"/selection.json").json().value("state",std::string{})=="failed","旧回执不能在换边后变成成功");
    expect(post_context(gsi_config.port,timestamp+2,"de_mirage","T"),"重新回到T阵营");
    const auto restored=get(port,"/context.json").json().value("generation",std::string{});
    expect(restored!=generation && select_plan(port,"t.json",generation).status==409,"T到CT再T不能复活旧请求");
    expect(select_plan(port,"t.json",restored).status==202,"新页面身份重新选择");
    const auto current=server.poll_selection();if(old)server.finish_selection(*old,nullptr,"过期回执");
    expect(current && server.selection_current(*current),"旧完成回执不覆盖新在途请求");
    if(current)server.finish_selection(*current,nullptr,"尚有未保存修改");
    expect(get(port,"/selection.json").json().value("reason",std::string{})=="尚有未保存修改","手机显示App返回的选择失败原因");
    server.stop();gsi->stop();
    for(const auto* name:{"standing.png","aim.png","reference.json"})std::filesystem::remove(resources/name);
    std::filesystem::remove(resources);std::filesystem::remove(base/"references");
    std::filesystem::remove(path);std::filesystem::remove(plans/"ct.json");
    std::filesystem::remove(base/"review-marks.json");
    std::filesystem::remove(base/"name-corrections.json");
    std::filesystem::remove(plans);std::filesystem::remove(base);
}
void selection_snapshot_type_tests(const std::filesystem::path& root) {
    auto gsi = std::make_shared<weapon::GsiReceiver>();
    weapon::GsiConfig gsi_config; gsi_config.enabled = true; gsi_config.port = unused_port(); gsi_config.ttl_ms = 3000;
    expect(gsi->start(gsi_config),"不完整选择快照使用独立回环GSI");
    const std::array<Json,6> malformed{Json{},Json::object(),Json::array(),Json{{"map",7}},Json{{"map",nullptr}},Json(4)};
    for (const auto& value : malformed) {
        grenade_web::Server server;
        grenade_web::Config config; config.bind_address = "127.0.0.1"; config.port = 0; config.plans_root = utf8(root);
        expect(server.start(config,gsi),"每种未就绪快照使用生产网页服务");
        const auto port = server.snapshot().port;
        expect(post_context(gsi_config.port,utc_seconds(),"de_mirage","T"),"不完整选择快照仍有有效GSI");
        debug_session::Snapshot selected;
        selected.movement_test_enabled = true; selected.movement_test_mode = debug_session::Mode::GRENADE_TEST;
        selected.grenade_selected_path = utf8(root/"t.json");
        selected.grenade_current = selected.grenade_baseline = value;
        server.publish_capture(std::make_shared<const debug_session::Snapshot>(selected),AppConfig{},true);
        const auto response = get(port,"/selection.json");
        const auto selection = response.json();
        expect(response.status==200 && selection.is_object() && selection.value("actual_plan_id",std::string("old")).empty() &&
            selection["guidance"]["state"]=="hidden", "空或错误类型的道具快照不得终止网页线程或暴露旧选择");
        if (response.status==200) {
            expect(get(port,"/context.json").status==200,"错误选择快照后共享GSI接口继续响应");
            const auto capture = get(port,"/capture-context.json");
            expect(capture.status==200 && !capture.json().value("ready",true) && server.snapshot().running,
                "错误选择快照后F10返回未就绪而不是urlopen超时");
        }
        server.stop();
    }
    gsi->stop();
}
void capture_context_tests(const std::filesystem::path& root) {
    const auto directory = root / "capture-context";
    std::filesystem::create_directory(directory);
    const auto path = directory / "selected.json";
    const std::string raw = R"({"schema_version":3,"name":"T1 VIP","map":"de_mirage","location":"","notes":"","voice_command":"","actions":[{"type":"key","key":"SPACE","start_ms":0,"duration_ms":100}],"mask":{"enabled":false,"wasd":0,"start_ms":-1,"duration_ms":0}})";
    { std::ofstream file(path,std::ios::binary); file << raw; }
    auto gsi = std::make_shared<weapon::GsiReceiver>();
    weapon::GsiConfig gsi_config; gsi_config.enabled = true; gsi_config.port = unused_port(); gsi_config.ttl_ms = 700;
    expect(gsi->start(gsi_config),"F10只读上下文使用独立回环GSI夹具");
    grenade_web::Server server;
    grenade_web::Config config; config.bind_address = "127.0.0.1"; config.port = 0; config.plans_root = utf8(directory);
    expect(server.start(config,gsi),"F10只读上下文服务启动");
    const auto port = server.snapshot().port;
    AppConfig controls;
    controls.keyboard.anomaly_mark_virtual_keys.clear(); // 用户已清空旧F9异常标记绑定。
    debug_session::Snapshot selected;
    selected.movement_test_enabled = true; selected.movement_test_mode = debug_session::Mode::GRENADE_TEST;
    selected.grenade_selected_path = utf8(path); selected.grenade_current = Json::parse(raw);
    selected.grenade_baseline = selected.grenade_current;
    const auto publish = [&](bool available = true) {
        server.publish_capture(std::make_shared<const debug_session::Snapshot>(selected),controls,available,"Runtime尚未停止");
    };
    const auto read = [&] { return get(port,"/capture-context.json").json(); };
    const auto rejected = [&] {
        const auto value = read();
        expect(value.is_object() && !value.value("ready",true) && value.value("remaining_ms",1)==0 &&
            value["plan"].is_object() && value["plan"].empty() && value.value("plan_id",std::string("old")).empty() &&
            value.value("plan_sha256",std::string("old")).empty() && !value.value("reason",std::string{}).empty(),
            "未就绪的F10上下文清空方案和摘要并给出原因");
        return value;
    };
    rejected();
    publish(); rejected();
    const auto timestamp = utc_seconds();
    expect(post_context(gsi_config.port,timestamp,"de_mirage","T"),"F10夹具建立有效本地GSI");
    const auto ready = read();
    expect(ready.value("ready",false) && ready.value("plan_id",std::string{})=="selected.json" &&
        ready["plan"]==Json::parse(raw) && ready.value("plan_sha256",std::string{})==
            "8bfc1ece2235cf8cea469335b9ee07126792aac7b822b36972defe94450b24ac" &&
        ready.value("remaining_ms",0)>0 && ready.value("remaining_ms",701)<=700 && ready.size()==9,
        "F10返回实际启用方案的原JSON和SHA，不暴露路径或其他Session字段");
    publish();
    expect(read()["generation"]==ready["generation"],"相同选择与心跳刷新不制造新采集身份");
    const auto set_selected = [&](const Json& plan) {
        { std::ofstream file(path,std::ios::binary); file << plan.dump(); }
        selected.grenade_current = selected.grenade_baseline = plan; publish();
    };
    auto custom = Json::parse(raw);
    custom["name"] = "T垃圾桶左 拱门烟"; custom["team"] = "T";
    set_selected(custom);
    expect(read().value("ready",false) && read()["plan"]==custom &&
        get(port,"/capture-context.json?role=standing").json().value("ready",false),
        "自定义名称使用显式T阵营，F9/F10均可采集");
    const auto custom_catalog = get(port,"/catalog.json").json();
    expect(custom_catalog.is_array() && custom_catalog.size()==1 && custom_catalog[0].value("team",std::string{})=="T",
        "OBS菜单清单导出自定义道具的显式阵营");
    custom["team"] = "CT"; custom["name"] = "T1 名称不能覆盖阵营"; set_selected(custom);
    expect(rejected().value("reason",std::string{})=="当前方案与游戏地图或本地阵营不匹配",
        "显式CT不能因名称T1绕过当前T阵营校验");
    custom["team"] = "T"; custom["name"] = "完全自由的名称"; set_selected(custom);
    expect(read().value("ready",false),"无阵营前缀的名称也可使用显式阵营采集");
    { std::ofstream file(path,std::ios::binary); file << raw; }
    selected.grenade_current = selected.grenade_baseline = Json::parse(raw); publish();
    selected.grenade_current["name"] = "T1 未保存"; publish(); rejected();
    selected.grenade_current = selected.grenade_baseline; publish();
    expect(read().value("ready",false) && read()["generation"]!=ready["generation"],"脏草稿恢复不能复活旧采集身份");
    selected.busy = true; selected.physical = true; selected.state = debug_session::State::RUNNING; publish(); rejected();
    selected.busy = false; selected.state = debug_session::State::COMPLETED; publish();
    expect(read().value("ready",false),"试投成功且已清理后允许F10，physical历史属性不阻断采图");
    selected.cleanup_unknown = true; publish(); rejected(); selected.cleanup_unknown = false;
    selected.movement_test_enabled = false; publish(); rejected(); selected.movement_test_enabled = true;
    selected.movement_test_mode = debug_session::Mode::MOVEMENT_TEST; publish(); rejected();
    selected.movement_test_mode = debug_session::Mode::GRENADE_TEST;
    publish(false); rejected();
    controls.keyboard.debug_test_enabled = true; controls.keyboard.debug_test_virtual_keys = {0x22}; publish();
    expect(rejected().value("reason",std::string{}).find("PgDn")!=std::string::npos,"设备侧自定义PgDn与瞄点采集冲突时拒绝");
    const auto read_standing=[&] { return get(port,"/capture-context.json?role=standing").json(); };
    expect(read_standing().value("ready",false),"PgDn占用不影响独立PgUp采集");
    controls.keyboard.debug_test_virtual_keys = {0x21}; publish();
    expect(read().value("ready",false) && !read_standing().value("ready",true) &&
        read_standing().value("reason",std::string{}).find("PgUp")!=std::string::npos,
        "PgUp占用只影响站位采集，不影响PgDn");
    for (int old_key : {0x78,0x79}) {
        controls.keyboard.debug_test_virtual_keys = {old_key}; publish();
        expect(read().value("ready",false) && read_standing().value("ready",false),
            "旧F9/F10控制绑定不得再阻断PgUp/PgDn采集");
    }
    controls.keyboard.debug_test_enabled = false; publish();
    expect(read().value("ready",false),"未启用的F10草稿绑定不占用采集键");
    controls.trigger.enabled = true; controls.trigger.fire_enabled = true; controls.trigger.hold_virtual_key = 0x22; publish(); rejected();
    controls.trigger.enabled = false; publish();
    const auto before_bytes_change = read();
    { std::ofstream file(path,std::ios::binary | std::ios::app); file << '\n'; }
    const auto bytes_changed = read();
    expect(bytes_changed.value("ready",false) && bytes_changed["plan"]==ready["plan"] &&
        bytes_changed["plan_sha256"]!=before_bytes_change["plan_sha256"] &&
        bytes_changed["generation"]!=before_bytes_change["generation"],"源文件仅格式变化仍更新原始字节摘要与采集身份");
    write_plan(path,"T1 已变更","de_mirage"); rejected();
    { std::ofstream file(path,std::ios::binary); file << raw; }
    selected.grenade_selected_path = utf8(root / "t.json"); publish(); rejected();
    selected.grenade_selected_path = utf8(path); publish();
    expect(post_context(gsi_config.port,timestamp+1,"de_nuke","T"),"F10换图输入成功"); rejected();
    expect(post_context(gsi_config.port,timestamp+2,"de_mirage","T"),"F10地图恢复输入成功"); publish();
    expect(read().value("ready",false),"地图恢复后重新取得当前采集上下文");
    std::this_thread::sleep_for(1050ms);
    expect(post_context(gsi_config.port,timestamp+3,"de_mirage","T"),"只刷新GSI而不续App心跳");
    expect(rejected().value("reason",std::string{}).find("界面状态")!=std::string::npos,"App心跳过期时有效GSI不能续命旧选择");
    publish(); expect(read().value("ready",false),"App新心跳恢复当前选择");
    std::this_thread::sleep_for(750ms); publish(); rejected();
    gsi->stop(); publish(); rejected();
    server.stop();
    expect(server.start(config,gsi),"F10服务对象可以重启");
    expect(!get(server.snapshot().port,"/capture-context.json").json().value("ready",true),"服务重启不继承旧App选择心跳");
    server.stop();
    std::filesystem::remove(path); std::filesystem::remove(directory);
}
void video_sync_tests(const std::filesystem::path& root) {
    // 仅创建未启动的共享GSI对象；同步诊断不依赖游戏、Runtime或输入设备。
    auto gsi = std::make_shared<weapon::GsiReceiver>();
    grenade_web::Server server; grenade_web::Config config;
    config.bind_address = "127.0.0.1"; config.port = 0; config.plans_root = utf8(root);
    expect(server.start(config,gsi),"视频同步使用生产HTTP服务且不启动GSI或设备");
    auto port = server.snapshot().port;
    AppConfig controls;
    const auto publish = [&] { server.publish_video_sync(controls,true); };
    const auto status = [&] { return get(port,"/sync-status.json").json(); };
    const auto packet = video_sync_paint("SYNC-main");
    expect(!status().value("available",true) && status().value("shortcut",std::string{}) == "Ctrl+F7" &&
        post_video_sync(port,packet).status == 409,"无录制心跳时同步状态和POST均明确拒绝");
    server.publish_video_sync(controls,false,"详细记录已关闭");
    expect(status().value("reason",std::string{}) == "详细记录已关闭","App拒绝原因保持原文");
    controls.keyboard.aim_hold_virtual_keys = {0x76}; publish();
    expect(!status().value("available",true) && status().value("reason",std::string{}).find("F7") != std::string::npos &&
        post_video_sync(port,packet).status == 409,"控制键F7冲突时Ctrl+F7不可用于同步");
    controls.keyboard.aim_hold_virtual_keys.clear(); publish();
    expect(status().value("available",false),"没有按键冲突且新鲜记录心跳时可打点");
    std::this_thread::sleep_for(1100ms);
    expect(!status().value("available",true) && status().value("reason",std::string{}).find("过期") != std::string::npos &&
        post_video_sync(port,packet).status == 409,"App停止发布后1秒心跳过期，旧可用状态不能继续打点");
    publish();
    const auto first = post_video_sync(port,packet);
    expect(first.status == 200,"绘制阶段接受独立同步消息");
    if (first.status != 200) { server.stop(); return; }
    const auto reply = first.json();
    expect(reply.value("state",std::string{}) == "queued" && reply.value("archive_status",std::string{}) == "pending_app_delivery" &&
        reply.value("marker_id",std::string{}) == "SYNC-main","HTTP成功仅表示待交付归档，保留同一标记编号");
    expect(post_video_sync(port,packet).body == first.body,"同一绘制重复提交返回原始辅助机时间，不重复入队");
    auto changed = packet; changed["source_session"] = "other-source";
    expect(post_video_sync(port,changed).status == 409,"同步编号不能改绑其他来源会话");
    const auto paint_record = server.poll_video_sync();
    const auto paint_metadata = paint_record ? Json::parse(*paint_record,nullptr,false) : Json::object();
    expect(paint_metadata.value("stage",std::string{}) == "paint" && !paint_metadata.value("clock_mapping_available",true) &&
        paint_metadata.contains("video_pts_ns") && paint_metadata["video_pts_ns"].is_null() &&
        !paint_metadata.value("capture_verified",true) && !server.poll_video_sync(),"绘制记录只交付一次，未取得回执/录像时不虚构映射或PTS");
    auto receipt = video_sync_receipt(packet,reply);
    changed = receipt; changed["aux_received_steady_ns"] = std::to_string(std::stoll(reply["aux_received_steady_ns"].get<std::string>()) + 1);
    expect(post_video_sync(port,changed).status == 409,"回执必须回显服务实际采样时间");
    changed = receipt; changed["source_paint_end_steady_ns"] = packet["source_paint_begin_steady_ns"];
    expect(post_video_sync(port,changed).status == 409,"回执不能改写已经接受的绘制区间");
    expect(post_video_sync(port,video_sync_receipt(packet,reply,-1)).status == 409 &&
        post_video_sync(port,video_sync_receipt(packet,reply,2000000001)).status == 409,"负网络往返及超过2秒交换拒绝，不能形成可信映射");
    expect(post_video_sync(port,receipt).status == 200 && post_video_sync(port,receipt).status == 200,
        "合法双阶段回执与同内容重传均接受");
    const auto receipt_record = server.poll_video_sync();
    const auto mapped = receipt_record ? Json::parse(*receipt_record,nullptr,false) : Json::object();
    const auto auxiliary = std::stoll(reply["aux_received_steady_ns"].get<std::string>());
    const auto source_send = std::stoll(packet["source_send_steady_ns"].get<std::string>());
    expect(mapped.value("stage",std::string{}) == "receipt" && mapped.value("clock_mapping_available",false) &&
        mapped.value("mapped_paint_begin_aux_steady_ns",std::string{}) == std::to_string(auxiliary - 3500000) &&
        mapped.value("mapped_paint_end_aux_steady_ns",std::string{}) == std::to_string(auxiliary - 2500000) &&
        mapped.value("offset_aux_minus_source_ns",std::string{}) == std::to_string((auxiliary - source_send) - 1500000) &&
        mapped.value("network_round_trip_ns",std::string{}) == "3000001" &&
        mapped.value("network_uncertainty_ns",std::string{}) == "1500001" &&
        mapped.value("offset_rounding_ns",std::string{}) == "1" && !server.poll_video_sync(),
        "大纪元整数映射保持精度，半纳秒向上计误差，回执只交付一次");
    changed = receipt; changed["source_reply_received_steady_ns"] = std::to_string(std::stoll(receipt["source_reply_received_steady_ns"].get<std::string>()) + 1);
    expect(post_video_sync(port,changed).status == 409,"同编号第二份不同回执不能覆盖已交付映射");
    changed = packet; changed["marker_id"] = "../bad";
    expect(post_video_sync(port,changed).status == 400,"标记编号只接受有界安全ASCII");
    changed = packet; changed["source_send_steady_ns"] = 42;
    expect(post_video_sync(port,changed).status == 400,"纳秒必须为十进制字符串，避免JSON数值精度丢失");
    changed = packet; changed["duration_ms"] = true;
    expect(post_video_sync(port,changed).status == 400,"布尔值不能替代固定2000ms显示时长");
    const auto blocked_packet = video_sync_paint("SYNC-blocked-receipt"); publish();
    const auto blocked_reply = post_video_sync(port,blocked_packet).json();
    for (int index = 0; index < 15; ++index) {
        publish(); expect(post_video_sync(port,video_sync_paint("SYNC-fill-" + std::to_string(index))).status == 200,
            "16条后台交付容量以内允许多个标记");
    }
    const auto overflow_packet = video_sync_paint("SYNC-overflow");
    expect(post_video_sync(port,overflow_packet).status == 409 &&
        post_video_sync(port,video_sync_receipt(blocked_packet,blocked_reply)).status == 409,
        "绘制与回执共用16条有界队列，满载不假报接收成功");
    int drained = 0; while (server.poll_video_sync()) ++drained;
    expect(drained == 16,"满载拒绝没有留下半条幂等记录或重复交付");
    publish();
    expect(post_video_sync(port,overflow_packet).status == 200 &&
        post_video_sync(port,video_sync_receipt(blocked_packet,blocked_reply)).status == 200,
        "队列恢复后先前被拒绝的绘制和回执仍可重试");
    while (server.poll_video_sync()) {}
    for (int index = 18; index < 64; ++index) {
        publish(); expect(post_video_sync(port,video_sync_paint("SYNC-limit-" + std::to_string(index))).status == 200,
            "会话64个唯一编号预算内可持续交付");
        server.poll_video_sync();
    }
    const auto capped = post_video_sync(port,video_sync_paint("SYNC-limit-overflow"));
    expect(capped.status == 409 && capped.json().value("reason",std::string{}).find("64") != std::string::npos &&
        post_video_sync(port,packet).status == 200 && !server.poll_video_sync(),
        "64条幂等缓存满后拒绝新编号，旧编号重传不复活或重归档");
    server.publish_video_sync(controls,false,"录制切段"); publish();
    const auto old_receipt = video_sync_receipt(packet,reply);
    expect(post_video_sync(port,old_receipt).status == 409 && !server.poll_video_sync(),"录制切段清空旧映射，旧回执不能进入新段");
    expect(post_video_sync(port,packet).status == 200,"新录制段可以重新开始独立同步会话");
    server.publish_video_sync(controls,false,"记录关闭"); publish();
    expect(!server.poll_video_sync() && status().value("discarded_records",0) == 1 &&
        server.snapshot().video_sync_discarded_records == 1,
        "记录关闭丢弃未交付标记并显示丢弃数，不冒称落盘也不串入下段");
    expect(post_video_sync(port,packet).status == 200,"清空后重新接受绘制");
    std::this_thread::sleep_for(1100ms); publish();
    expect(!server.poll_video_sync() && status().value("discarded_records",0) == 2,
        "旧心跳恢复同样清除未交付标记，不能复活过期队列");
    expect(post_video_sync(port,packet).status == 200,"重启前保留一个未交付标记用于隔离回归");
    server.stop(); expect(server.start(config,gsi),"同步服务可重启"); port = server.snapshot().port;
    expect(!status().value("available",true) && !server.poll_video_sync(),"服务重启清空心跳、队列及幂等缓存");
    publish(); expect(post_video_sync(port,old_receipt).status == 409,"服务重启拒绝旧响应回执");
    expect(post_video_sync(port,packet).status == 200,"服务重启后的新绘制独立接收");
    std::string oversized(4097,'x');
    expect(http_exchange(port,"POST /sync-marker.json HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: 4097\r\n\r\n" + oversized).status == 400,
        "视频同步固定路由请求体超过4096字节拒绝");
    expect(http_exchange(port,"POST /select.json HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: 1025\r\n\r\n" + std::string(1025,'x')).status == 400,
        "同步路由扩容不放宽原选择接口1024字节上限");
    server.stop();
}
void catalog_limits(const std::filesystem::path& root, const std::shared_ptr<weapon::GsiReceiver>& gsi) {
    const auto directory = root / "catalog-limits";
    std::filesystem::create_directory(directory);
    grenade_web::Config config; config.bind_address = "127.0.0.1"; config.port = 0; config.plans_root = utf8(directory);
    grenade_web::Server server;
    const auto rejected = [&](const char* reason) {
        expect(server.start(config,gsi),"预算用例启动同一生产网页服务");
        const auto begin = Clock::now();
        const auto result = get(server.snapshot().port,"/catalog.json");
        expect(result.status == 503 && Clock::now()-begin < 2s &&
            server.snapshot().error.find(reason) != std::string::npos,"超预算清单快速拒绝且保留明确原因");
        expect(get(server.snapshot().port,"/context.json").status == 200,"超预算只影响清单，状态接口仍可用");
        const auto before_stop = Clock::now();
        server.stop();
        expect(!server.snapshot().running && Clock::now()-before_stop < 500ms,"超预算扫描后仍可正常停止");
    };
    // 连不参与解析的条目也计入遍历预算，防止大量临时文件拖住退出。
    // 目录预算已扩展到 8192，以容纳全量 by-map 候选（按地图/阵营显示）。
    for (int i=0;i<8193;++i) { std::ofstream file(directory / (std::to_string(i) + ".tmp")); }
    rejected("8192");
    for (int i=0;i<8193;++i) std::filesystem::remove(directory / (std::to_string(i) + ".tmp"));
    const auto oversized = directory / "oversized.json";
    { std::ofstream file(oversized,std::ios::binary); }
    std::filesystem::resize_file(oversized,16 * 1024 * 1024 + 1);
    rejected("16MiB");
    std::filesystem::remove(oversized);
    // 各文件均小于单文件上限，坏JSON也不能绕过累计读取预算。
    for (int i=0;i<3;++i) {
        const auto path = directory / (std::to_string(i) + ".json");
        { std::ofstream file(path,std::ios::binary); }
        std::filesystem::resize_file(path,12 * 1024 * 1024);
    }
    rejected("32MiB");
    for (int i=0;i<3;++i) std::filesystem::remove(directory / (std::to_string(i) + ".json"));
    write_plan(directory / "valid.json","Mirage T1 有效方案","de_mirage");
    { std::ofstream file(directory / "bad.json"); file << "{\"name\":\"a\",\"name\":\"b\"}"; }
    expect(server.start(config,gsi),"预算失败后可重启并重新读取已修复的目录");
    const auto restored = get(server.snapshot().port,"/catalog.json").json();
    expect(restored.is_array() && restored.size()==1 && restored[0].value("id",std::string{})=="valid.json",
        "有效方案仍用生产解析器读取，重复字段坏文件跳过");
    server.stop();
    std::filesystem::remove(directory / "valid.json");
    std::filesystem::remove(directory / "bad.json");
    std::filesystem::remove(directory);
}
struct StressResources {
    std::uint64_t private_bytes = 0;
    DWORD handles = 0;
    std::uint32_t threads = 0;
    Json json() const {
        return {{"private_bytes",private_bytes},{"handles",handles},{"threads",threads}};
    }
};
StressResources stress_resources() {
    StressResources sample;
    PROCESS_MEMORY_COUNTERS_EX memory{}; memory.cb = sizeof(memory);
    if (!GetProcessMemoryInfo(GetCurrentProcess(),reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory),sizeof(memory)) ||
        !GetProcessHandleCount(GetCurrentProcess(),&sample.handles))
        throw std::runtime_error("读取本进程内存或句柄失败");
    sample.private_bytes = static_cast<std::uint64_t>(memory.PrivateUsage);
    const auto snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD,GetCurrentProcessId());
    if (snapshot == INVALID_HANDLE_VALUE) throw std::runtime_error("读取本进程线程快照失败");
    THREADENTRY32 entry{}; entry.dwSize = sizeof(entry);
    if (!Thread32First(snapshot,&entry)) {
        CloseHandle(snapshot);
        throw std::runtime_error("读取本进程首个线程失败");
    }
    do {
        if (entry.th32OwnerProcessID == GetCurrentProcessId()) ++sample.threads;
    } while (Thread32Next(snapshot,&entry));
    const auto error = GetLastError();
    CloseHandle(snapshot);
    if (error != ERROR_NO_MORE_FILES || !sample.threads)
        throw std::runtime_error("本进程线程计数不完整");
    return sample;
}
Json stress_timing(const std::vector<double>& values) {
    auto sorted = values;
    std::sort(sorted.begin(),sorted.end());
    double sum = 0; for (const auto value : values) sum += value;
    return {{"samples",values.size()},{"mean_ms",sum/values.size()},
        {"p50_ms",sorted[(sorted.size()+1)/2-1]},
        {"p95_ms",sorted[(sorted.size()*95+99)/100-1]},{"max_ms",sorted.back()}};
}
// 只拥有本模式唯一子目录中的四个文件；异常收尾也不递归处理调用方目录。
struct StressFixture {
    std::filesystem::path root;
    ~StressFixture() {
        const std::array<std::filesystem::path,8> owned{
            root/"plans"/"t.json",root/"references"/"t"/"reference.json",
            root/"references"/"t"/"standing.png",root/"references"/"t"/"aim.png",
            root/"references"/"t",root/"references",root/"plans",root};
        for (const auto& path : owned) {
            std::error_code error;
            std::filesystem::remove(path,error);
            if (error) std::cerr << "[失败] 资源压力夹具清理失败：" << utf8(path) << '\n';
        }
    }
};
int resource_stress(int argc, char** argv) {
    if (argc != 3) return 2;
    const auto base = std::filesystem::u8path(argv[2]).lexically_normal();
    if (!base.is_absolute() || base.filename().empty()) {
        std::cerr << "资源压力夹具根必须是绝对目录\n";
        return 2;
    }
    const auto root = base/("web-stress-"+std::to_string(GetCurrentProcessId())+"-"+
        std::to_string(Clock::now().time_since_epoch().count()));
    const auto require = [](bool condition, const char* message) {
        if (!condition) throw std::runtime_error(message);
    };
    try {
        for (auto path=base; !path.empty(); path=path.parent_path()) {
            const auto attributes = GetFileAttributesW(path.c_str());
            require(attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_REPARSE_POINT),
                "资源压力夹具路径不能经过重解析点");
            if (path == path.root_path()) break;
        }
        std::filesystem::create_directories(base);
        require(std::filesystem::create_directory(root),"资源压力夹具唯一目录已存在");
        {
            StressFixture cleanup{root};
            const auto plans=root/"plans", resources=root/"references"/"t";
            std::filesystem::create_directory(plans);
            std::filesystem::create_directories(root/"references");
            std::filesystem::create_directory(resources);
            write_plan(plans/"t.json","T1 网页资源压力测试","de_mirage");
            Json plan; {std::ifstream input(plans/"t.json"); input>>plan;}
            std::array<std::string,2> expected_images;
            for (std::size_t index=0; index<expected_images.size(); ++index) {
                // 空间渐变能覆盖全屏PNG解码；压缩后仍落在原HTTP helper的2MiB预算内。
                cv::Mat pixels(1440,2560,CV_8UC3);
                for (int y=0; y<pixels.rows; ++y) {
                    auto* row=pixels.ptr<cv::Vec3b>(y);
                    for (int x=0; x<pixels.cols; ++x) row[x]=cv::Vec3b(
                        static_cast<unsigned char>((x/16+y/32+index*29)%256),
                        static_cast<unsigned char>((x/32+y/8+index*47)%256),
                        static_cast<unsigned char>((x/8+y/16+index*71)%256));
                }
                std::vector<unsigned char> encoded;
                require(cv::imencode(".png",pixels,encoded,{cv::IMWRITE_PNG_COMPRESSION,3}),
                    "合成全屏PNG编码失败");
                require(encoded.size()<2*1024*1024-4096,"合成PNG超过原HTTP接收预算");
                expected_images[index].assign(encoded.begin(),encoded.end());
                std::ofstream output(resources/(index ? "aim.png" : "standing.png"),std::ios::binary);
                output.write(expected_images[index].data(),static_cast<std::streamsize>(expected_images[index].size()));
                require(static_cast<bool>(output),"写入合成全屏PNG失败");
            }
            const Json reference{{"schema_version",1},{"plan_id","t.json"},{"reference_id","t"},
                {"manual_throw_verified",true},{"plan",plan},{"standing_image","standing.png"},{"aim_image","aim.png"},
                {"geometry",{{"source_width",2560},{"source_height",1440},{"roi_x",1120},{"roi_y",560},
                    {"roi_width",320},{"roi_height",320},{"scale_x",1},{"scale_y",1}}},
                {"image_sha256",{{"standing_image",image_hash(resources/"standing.png")},
                    {"aim_image",image_hash(resources/"aim.png")}}}};
            {std::ofstream output(resources/"reference.json",std::ios::binary); output<<reference.dump();
                require(static_cast<bool>(output),"写入合成参考清单失败");}
            const auto before=stress_resources();
            auto gsi=std::make_shared<weapon::GsiReceiver>();
            weapon::GsiConfig gsi_config; gsi_config.enabled=true; gsi_config.port=unused_port(); gsi_config.ttl_ms=10000;
            require(gsi_config.port && gsi->start(gsi_config),"资源压力测试GSI启动失败");
            grenade_web::Server server;
            grenade_web::Config config; config.bind_address="127.0.0.1"; config.port=0; config.plans_root=utf8(plans);
            require(server.start(config,gsi),"资源压力测试网页服务启动失败");
            const auto port=server.snapshot().port;
            require(port!=0,"资源压力测试未取得监听端口");
            std::string revision;
            std::array<std::vector<double>,3> timing;
            const auto round = [&] {
                require(post_context(gsi_config.port,utc_seconds(),"de_mirage","T"),"合成GSI心跳失败");
                const auto request = [&](std::size_t metric, const std::string& target) {
                    const auto started=Clock::now();
                    auto response=get(port,target);
                    timing[metric].push_back(std::chrono::duration<double,std::milli>(Clock::now()-started).count());
                    require(response.status==200,"资源压力HTTP请求未成功");
                    return response;
                };
                const auto manifest=request(0,"/reference.json?plan_id=t.json").json();
                require(manifest.is_object() && manifest.value("plan_id",std::string{})=="t.json" &&
                    manifest.value("standing_ready",false) && manifest.value("aim_ready",false) &&
                    manifest.value("standing_width",0)==2560 && manifest.value("standing_height",0)==1440,
                    "资源压力参考清单或图片尺寸不一致");
                const auto current=manifest.value("revision",std::string{});
                require(!current.empty() && (revision.empty() || current==revision),"重复请求改变了参考修订");
                revision=current;
                for (std::size_t index=0; index<expected_images.size(); ++index) {
                    const auto image=request(index+1,std::string("/reference/")+(index ? "aim" : "standing")+
                        ".png?plan_id=t.json&revision="+revision);
                    require(image.body==expected_images[index],"完整PNG响应字节与合成原图不同");
                }
            };
            for (int index=0; index<6; ++index) round();
            const auto warmed=stress_resources();
            std::cout<<Json{{"phase","warmup"},{"rounds",6},{"resources",warmed.json()},
                {"before_start",before.json()},{"png_bytes",{expected_images[0].size(),expected_images[1].size()}},
                {"scope","synthetic_loopback_http_without_runtime_or_device"}}.dump()<<'\n'<<std::flush;
            for (int batch=0; batch<4; ++batch) {
                for (auto& values:timing) values.clear();
                for (int index=0; index<12; ++index) round();
                const auto sample=stress_resources();
                std::cout<<Json{{"phase","batch"},{"batch",batch+1},{"rounds",12},{"resources",sample.json()},
                    {"manifest",stress_timing(timing[0])},{"standing",stress_timing(timing[1])},
                    {"aim",stress_timing(timing[2])}}.dump()<<'\n'<<std::flush;
                require(sample.private_bytes<=warmed.private_bytes+32ULL*1024*1024,
                    "暖机后私有内存增长超过32MiB，需要检查逐请求留存");
                require(sample.handles<=warmed.handles+4,"暖机后句柄增长超过4个，需要检查套接字或文件释放");
                require(sample.threads<=warmed.threads+2,"暖机后线程增长超过2个，需要检查后台生命周期");
            }
            server.stop(); gsi->stop();
            const auto stopped=stress_resources();
            std::cout<<Json{{"phase","stopped"},{"resources",stopped.json()},{"before_start",before.json()}}.dump()<<'\n'<<std::flush;
            require(stopped.private_bytes<=warmed.private_bytes+32ULL*1024*1024,"服务停止后私有内存超出暖机预算");
            require(stopped.handles<=before.handles+4,"服务停止后未回收句柄");
            require(stopped.threads<=before.threads+2,"服务停止后未回收后台线程");
        }
        require(!std::filesystem::exists(root),"资源压力夹具未完整逐文件清理");
    } catch (const std::exception& error) {
        expect(false,error.what());
        return 1;
    }
    std::cout<<"网页全屏双图资源压力检查通过；不代表真实NDI或长时游戏验收\n";
    return 0;
}
int preview(int argc, char** argv) {
    grenade_web::Config config; config.bind_address = "127.0.0.1"; config.port = 0;
    std::string root;
    int seconds = 0;
    for (int i=1;i+1<argc;i+=2) {
        const std::string option = argv[i];
        if (option == "--preview-root") root = argv[i+1];
        else {
            int value = 0; const std::string text = argv[i+1];
            const auto parsed = std::from_chars(text.data(),text.data()+text.size(),value);
            if (parsed.ec != std::errc{} || parsed.ptr != text.data()+text.size()) return 2;
            if (option == "--preview-port" && value >= 0 && value <= 65535) config.port = static_cast<std::uint16_t>(value);
            else if (option == "--preview-seconds" && value > 0 && value <= 600) seconds = value;
            else return 2;
        }
    }
    if (argc % 2 != 1 || root.empty() || !seconds || !std::filesystem::is_directory(std::filesystem::u8path(root))) return 2;
    config.plans_root = root;
    auto gsi = std::make_shared<weapon::GsiReceiver>();
    weapon::GsiConfig gsi_config; gsi_config.enabled = true; gsi_config.port = unused_port();
    if (!gsi->start(gsi_config)) return 2;
    grenade_web::Server server;
    if (!server.start(config,gsi)) return 2;
    std::cout << "本机合成GSI只读预览；非真实游戏或设备验收。http://127.0.0.1:" << server.snapshot().port << "/\n" << std::flush;
    const auto deadline = Clock::now() + std::chrono::seconds(seconds);
    while (Clock::now() < deadline) {
        if (!post_context(gsi_config.port,utc_seconds(),"de_mirage","T")) return 2;
        std::this_thread::sleep_for(500ms);
    }
    server.stop(); gsi->stop();
    return 0;
}
}

namespace {
void radar_endpoints(const std::filesystem::path& root,
                     const std::shared_ptr<weapon::GsiReceiver>& gsi,
                     std::uint16_t gsi_port) {
    const auto cache = root / "radar-cache";
    std::filesystem::create_directories(cache);
    Json spawns = Json::object();
    spawns["schema_version"] = 1;
    spawns["maps"]["mirage"]["t"]["4"] = {{"x",1216.0},{"y",-115.0},{"z",-144.0},
        {"samples",1},{"verified",false},{"confidence","low"}};
    spawns["maps"]["mirage"]["ct"]["4"] = {{"x",-1656.0},{"y",-1800.0},{"z",-240.0},
        {"samples",1},{"verified",false},{"confidence","low"}};
    spawns["maps"]["de_ancient"]["t"]["1"] = {{"x",-350.0},{"y",-2100.0},{"z",0.0},
        {"samples",1},{"verified",false},{"confidence","low"}};
    spawns["maps"]["de_ancient"]["ct"]["1"] = {{"x",-1350.0},{"y",1700.0},{"z",0.0},
        {"samples",1},{"verified",false},{"confidence","low"}};
    {
        std::ofstream file(cache / "spawns.json",std::ios::binary);
        file << spawns.dump();
    }
    {
        std::ofstream file(cache / "anchors.json",std::ios::binary);
        file << Json{{"schema_version",1},{"anchors",Json::array()}}.dump();
    }
    radar::Config radar_config;
    radar_config.enabled = true;
    radar_config.cache_root = utf8(cache);
    auto service = std::make_shared<radar::Service>(radar_config);
    std::string radar_error;
    const auto loaded = service->load(radar_error);
    const std::string load_message = "雷达服务加载测试索引失败：" + radar_error;
    expect(loaded,load_message.c_str());
    grenade_web::Server server;
    grenade_web::Config config;
    config.bind_address = "127.0.0.1";
    config.port = 0;
    config.plans_root = utf8(root);
    expect(server.start(config,gsi,service),"带雷达服务启动生产HTTP服务");
    const auto port = server.snapshot().port;
    if (!port) { expect(false,"雷达接口用例没有得到端口"); return; }
    const auto empty = get(port,"/radar/position.json");
    expect(empty.status == 200 && !empty.json().value("valid",true) &&
        empty.headers.find("Cache-Control: no-store") != std::string::npos,
        "无帧时position.json明确不可用且不缓存");

    const auto repository = std::filesystem::path(__FILE__).parent_path().parent_path();
    const auto panel = [&](const char* name) {
        const auto frame = cv::imread((repository / "tests/fixtures/radar/obs_eval" / name).string());
        return frame.size() == cv::Size(2560,1440) ? frame(cv::Rect(10,10,479,479)).clone() : cv::Mat{};
    };
    const auto t_panel = panel("mirage-t.jpg");
    const auto ct_panel = panel("mirage-ct.jpg");
    expect(!t_panel.empty() && !ct_panel.empty(),"雷达接口用例读取真实Mirage帧失败");
    if (t_panel.empty() || ct_panel.empty()) { server.stop(); return; }
    const auto t_detection = radar::detect_self(t_panel);
    const auto ct_detection = radar::detect_self(ct_panel);
    expect(t_detection.valid && ct_detection.valid,"雷达接口用例真实帧必须唯一配对");
    const auto calibration_request = Json{{"map","de_mirage"},{"team","T"},
        {"point1",{{"slot",4},{"rx",t_detection.circle_x},{"ry",t_detection.circle_y}}},
        {"point2",{{"slot",4},{"rx",ct_detection.circle_x},{"ry",ct_detection.circle_y},{"team","CT"}}}};
    const auto calibration = post_json(port,"/radar/calibrate.json",calibration_request);
    expect(calibration.status == 200 && calibration.json().value("valid",false) &&
        calibration.json().value("a",0.0) * calibration.json().value("c",0.0) < 0,
        "两点标定HTTP接口必须返回a*c<0");
    const auto bad_calibration = post_json(port,"/radar/calibrate.json",
        Json{{"map","de_mirage"},{"team","T"},{"point1",{{"slot",4},{"rx",10.0},{"ry",10.0}}},
            {"point2",{{"slot",4},{"rx",11.0},{"ry",11.0}}}});
    expect(bad_calibration.status == 409,"退化两点必须返回409");
    const auto ancient_night_cal = post_json(port,"/radar/calibrate.json",
        Json{{"map","de_ancient_night"},{"team","T"},
            {"point1",{{"slot",1},{"rx",220.0},{"ry",400.0}}},
            {"point2",{{"slot",1},{"rx",120.0},{"ry",20.0},{"team","CT"}}}});
    expect(ancient_night_cal.status == 200 && ancient_night_cal.json().value("valid",false),
        "de_ancient_night 通过 /radar/calibrate.json 必须归一化命中 de_ancient 出生点并完成标定");

    std::vector<std::uint8_t> jpeg;
    cv::imencode(".jpg",t_panel,jpeg,{cv::IMWRITE_JPEG_QUALITY,90});
    const std::string jpeg_bytes(jpeg.begin(),jpeg.end());
    const auto frame_reply = post_radar_frame(port,"?map=de_mirage&team=T&request_id=0",jpeg_bytes);
    expect(frame_reply.status == 200 && frame_reply.json().value("valid",false) &&
        frame_reply.json().value("spawn_slot",0) == 4,
        "原始JPEG上传必须解出Mirage T4出生点");
    const auto initial = service->latest(std::chrono::steady_clock::now());
    const auto async_reply = post_radar_frame(port,"?map=de_mirage&team=T&request_id=0&async=1",jpeg_bytes);
    expect(async_reply.status == 200 && async_reply.json().value("valid",false) &&
        async_reply.json().value("reason",std::string{}) == "queued",
        "async=1 实时雷达帧必须走非阻塞单槽并立即返回 queued");
    // queued 只表示进入单槽。等待异步帧发布，避免拿前一帧全图结果与新帧 ROI 结果比较。
    const auto publish_deadline = std::chrono::steady_clock::now() + 1000ms;
    auto published = service->latest(std::chrono::steady_clock::now());
    while (initial && (!published || published->frame_seq <= initial->frame_seq) &&
           std::chrono::steady_clock::now() < publish_deadline) {
        std::this_thread::sleep_for(2ms);
        published = service->latest(std::chrono::steady_clock::now());
    }
    expect(initial && published && published->frame_seq > initial->frame_seq,
           "异步上传必须在限时内发布新帧");
    const auto position = get(port,"/radar/position.json").json();
    expect(position.value("valid",false) && position.value("spawn_slot",0) == 4 &&
        std::abs(position.value("x",0.0) - 1216) < 2 &&
        std::abs(position.value("y",0.0) + 115) < 2 &&
        position.contains("nearby") && position.value("age_ms",-1) >= 0,
        "position.json必须返回世界坐标、号位、nearby和age_ms");
    const auto last_frame = get(port,"/radar/last-frame.jpg");
    expect(last_frame.status == 200 &&
        last_frame.headers.find("Content-Type: image/jpeg") != std::string::npos &&
        last_frame.body.size() > 2 && static_cast<unsigned char>(last_frame.body[0]) == 0xFF &&
        static_cast<unsigned char>(last_frame.body[1]) == 0xD8,
        "验证面板必须能读取最近一帧原始JPEG");
    const auto exported = post_json(port,"/radar/frame-export.json",Json::object());
    const auto export_json = exported.json();
    expect(exported.status == 200 && export_json.value("ok",false) &&
        export_json.value("directory",std::string{}) == "frame-samples" &&
        !export_json.value("frame",std::string{}).empty() &&
        !export_json.value("metadata",std::string{}).empty(),
        "只读雷达帧导出必须返回保存的帧和元数据名称");
    if (exported.status == 200 && export_json.value("ok",false)) {
        const auto samples = cache / "frame-samples";
        const auto frame_file = samples / export_json.value("frame",std::string{});
        const auto metadata_file = samples / export_json.value("metadata",std::string{});
        expect(std::filesystem::exists(frame_file) && std::filesystem::exists(metadata_file),
            "帧导出文件必须落在 cache/frame-samples");
        std::ifstream input(frame_file,std::ios::binary);
        const std::vector<unsigned char> saved(
            (std::istreambuf_iterator<char>(input)),std::istreambuf_iterator<char>());
        expect(saved == std::vector<unsigned char>(jpeg.begin(),jpeg.end()),
            "帧导出必须保持上传 JPEG 原始字节");
        std::ifstream metadata_input(metadata_file,std::ios::binary);
        Json metadata;
        metadata_input >> metadata;
        expect(metadata.value("schema_version",0) == 1 && metadata.contains("position") &&
            metadata["position"].value("map",std::string{}) == "de_mirage" &&
            metadata["position"].value("team",std::string{}) == "T" &&
            metadata["position"].contains("fit_circle_x"),
            "帧导出元数据必须保存检测位置与亚像素诊断");
        const auto after_export = get(port,"/radar/position.json").json();
        expect(std::abs(after_export.value("radar_x",0.0) - position.value("radar_x",0.0)) < 1e-9 &&
            std::abs(after_export.value("radar_y",0.0) - position.value("radar_y",0.0)) < 1e-9,
            "只读帧导出不得改变最新位置");
    }
    const auto invalid_export = http_exchange(port,
        "POST /radar/frame-export.json HTTP/1.1\r\nHost: localhost\r\n"
        "Content-Type: application/json\r\nContent-Length: 2\r\n\r\n[]");
    expect(invalid_export.status == 409,"帧导出请求必须是 JSON 对象");
    const auto verify = post_json(port,"/radar/verify-spawn.json",
        Json{{"map","de_mirage"},{"team","T"},{"slot",4},{"verified",true}});
    expect(verify.status == 200 && verify.json().value("ok",false),
        "确认号位必须写回verified=true");
    const auto confirmed_position = get(port,"/radar/position.json").json();
    expect(confirmed_position.value("spawn_slot",0) == 4 &&
        confirmed_position.value("confidence",std::string{}) == "high",
        "确认后position必须返回高置信");

    expect(post_freezetime(gsi_port,"de_mirage","T"),
        "发送freezetime GSI失败");
    std::this_thread::sleep_for(520ms);
    const auto freezetime = get(port,"/context.json").json();
    const auto request = freezetime.contains("radar_request") ? freezetime["radar_request"] : Json();
    expect(freezetime.value("round_phase",std::string{}) == "freezetime" && request.is_object() &&
        request.value("reason",std::string{}) == "spawn" && request.value("id",0ull) > 0,
        "freezetime +0.5s 必须生成radar_request(spawn)");
    if (request.is_object()) {
        const auto request_id = request.value("id",0ull);
        const auto reply = post_radar_frame(port,"?map=de_mirage&team=T&request_id=" +
            std::to_string(request_id),jpeg_bytes);
        expect(reply.status == 200 && reply.json().value("valid",false),
            "按请求编号上传后必须返回有效位置");
        const auto after = get(port,"/context.json").json();
        expect(after["radar_request"].is_null(),"已抓帧的spawn请求不得重复下发");
        // 一个实测帧并不等于三帧确认。模拟页面在换回合时迟到的旧 HUD。
        expect(!service->confirmed_spawn(),"未满足确认条件");
        const auto stale = post_json(port,"/auto-hud.json",{{"matched",true},{"spawn",true},{"generation",after["generation"]},
            {"confirmed_spawn","T4"},{"position_distance",nullptr},{"position_matched",true},
            {"plan_id","old.json"},{"auto_selected",true}});
        const auto latest_hud = get(port,"/auto-hud.json").json();
        expect(stale.status==200 && !latest_hud.value("matched",true) &&
            !latest_hud.value("position_matched",true) && latest_hud.value("confirmed_spawn","").empty() &&
            !latest_hud.value("auto_selected",true) && latest_hud.value("plan_id","").empty(),
            "缺少当前服务确认时，旧页面回执不得向 OBS 宣称可用");
        const auto normal = post_json(port,"/auto-hud.json",{{"matched",true},{"spawn",false},{"generation",after["generation"]},
            {"position_distance",2.5},{"position_matched",true},{"plan_id","ordinary.json"}});
        expect(normal.status==200 && get(port,"/auto-hud.json").json().value("plan_id","")=="ordinary.json",
            "普通站位 HUD 继续使用实测结果");
    }
    // 超限正文由request_target在读取正文前拒绝；客户端继续写会收到RST，
    // 因此只验证连接被拒绝而非要求完整HTTP响应。
    Socket oversized{connect_to(port)};
    if (oversized.value != INVALID_SOCKET) {
        const std::string header = "POST /radar/frame HTTP/1.1\r\nHost: localhost\r\nContent-Type: image/jpeg\r\nContent-Length: 300000\r\n\r\n";
        send(oversized.value,header.data(),static_cast<int>(header.size()),0);
        char reply[512]{};
        const auto count = recv(oversized.value,reply,sizeof(reply),0);
        expect(count <= 0 || std::string_view(reply,static_cast<std::size_t>(count)).find("400") != std::string_view::npos,
            "雷达帧超过256KB必须拒绝");
    }
    expect(http_exchange(port,"POST /radar/frame HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: 2\r\n\r\n{}").status == 400,
        "雷达帧必须使用image/jpeg");
    expect(post_context(gsi_port,utc_seconds() + 10,"de_ancient_night","CT"),
        "向共享 GSI 发送 de_ancient_night 应成功");
    const auto ancient_night_ctx = get(port,"/context.json").json();
    expect(ancient_night_ctx.value("valid",false) &&
        ancient_night_ctx.value("map",std::string{}) == "de_ancient" &&
        ancient_night_ctx.value("team",std::string{}) == "CT",
        "GSI 上报 de_ancient_night 后 /context.json 必须返回归一化后的 de_ancient");
    server.stop();
}

void radar_color_menu(const std::filesystem::path& root) {
    const auto plans=root/"radar-menu"/"plans";
    std::filesystem::create_directories(plans);
    write_plan(plans/"t.json","T4 快烟","de_mirage");
    auto gsi=std::make_shared<weapon::GsiReceiver>();
    weapon::GsiConfig settings;
    settings.enabled=true; settings.port=unused_port(); settings.ttl_ms=5000;
    expect(gsi->start(settings),"雷达颜色夹具启动回环 GSI");
    const auto now=utc_seconds();
    expect(post_context(settings.port,now,"de_mirage","T"),"颜色夹具进入 Mirage");
    grenade_web::Config config;
    config.bind_address="127.0.0.1"; config.port=0; config.plans_root=utf8(plans);
    radar::Config radar_config;
    radar_config.enabled=true; radar_config.cache_root=utf8(root/"radar-cache");
    for (const auto* first : {"auto","green","auto"}) {
        grenade_web::Server server;
        auto service=std::make_shared<radar::Service>(radar_config);
        std::string error;
        expect(service->load(error),"重启时从测试缓存载入雷达");
        expect(server.start(config,gsi,service),"启动带雷达的颜色夹具");
        const auto port=server.snapshot().port;
        const auto context=[&] { return get(port,"/context.json").json(); };
        auto status=context();
        expect(status.value("radar_self_color","")==first,"旧配置默认自动，重启后保留最后一次手选或恢复自动");
        if (std::string_view(first)=="green") {
            const Json ordinary={{"matched",true},{"plan_id","t.json"},{"generation",status["generation"]}};
            expect(post_json(port,"/auto-hud.json",ordinary).status==200,"换图前普通推荐已发布");
            expect(post_context(settings.port,now+1,"de_ancient","CT"),"颜色夹具换图换边");
            status=context();
            expect(status.value("radar_self_color","")=="green" && status.value("map","")=="de_ancient",
                "换图不改变本人颜色");
            expect(!get(port,"/auto-hud.json").json().value("matched",true) &&
                   post_json(port,"/auto-hud.json",ordinary).status==409,
                   "换图后即使页面未发清空消息也不能残留旧站位推荐");
            const auto change=post_json(port,"/radar/self-color.json",{{"color","auto"},{"generation",status["generation"]}});
            expect(change.status==200 && context().value("radar_self_color","")=="auto","恢复自动并保存");
        } else if (status.value("map","")=="de_mirage") {
            const auto generation=status.value("generation","");
            expect(post_json(port,"/radar/self-color.json",{{"color","red"},{"generation",generation}}).status==409 &&
                context()["generation"]==generation,"不支持的颜色不得改变当前状态");
            expect(select_plan(port,"t.json",generation).status==202,"改色前存在旧颜色的待用方案");
            const auto old=server.poll_selection();
            const Json hud={{"matched",true},{"plan_id","t.json"},{"generation",generation},{"position_matched",true}};
            expect(post_json(port,"/auto-hud.json",hud).status==200,"改色前旧推荐有效");
            const auto reply=post_json(port,"/radar/self-color.json",{{"color","green"},{"generation",generation}});
            const auto current=context();
            expect(reply.status==200 && current.value("radar_self_color","")=="green" && current["generation"]!=generation,
                "手选绿色即时换代");
            expect(server.poll_radar_color_change() && !server.poll_radar_color_change(),
                "主线程必须只收到一次改色撤销通知");
            expect(old && !server.selection_current(*old) && !server.poll_selection(),"改色作废已经发出的选择");
            expect(!get(port,"/auto-hud.json").json().value("matched",true) &&
                post_json(port,"/auto-hud.json",hud).status==409 &&
                select_plan(port,"t.json",generation).status==409,"旧推荐、迟到 HUD、迟到选择均不可复活");
            expect(post_json(port,"/radar/self-color.json",{{"color","blue"},{"generation",generation}}).status==409,
                "迟到的旧颜色请求不可覆盖绿色");
            expect(post_json(port,"/radar/self-color.json",{{"color","green"},{"generation",current["generation"]}}).status==200 &&
                context()["generation"]==current["generation"],"相同值重送不清除新确认");
        }
        server.stop();
    }
    gsi->stop();
}
}

int main(int argc, char** argv) {
    Winsock winsock;
    if (!winsock.ready) return 1;
    if (argc > 1 && std::string_view(argv[1])=="--resource-stress") return resource_stress(argc,argv);
    if (argc > 1 && std::string(argv[1]).starts_with("--")) return preview(argc,argv);
    const auto base = argc > 1 ? std::filesystem::u8path(argv[1]) :
        (std::filesystem::temp_directory_path() / "xen-grenade-web-fixtures");
    const auto root = std::filesystem::absolute(base / ("run-" + std::to_string(GetCurrentProcessId()) + "-" +
        std::to_string(Clock::now().time_since_epoch().count()))).lexically_normal();
    std::filesystem::create_directories(root);
    write_plan(root / "t.json","Mirage T1 VIP R2","de_mirage");
    write_plan(root / "ct.json","Mirage CT来源5 B小烟","de_mirage");
    write_plan(root / "unknown.json","未标阵营","de_nuke");
    {
        Json plan;
        { std::ifstream file(root / "t.json"); if (!file) throw std::runtime_error("测试清单方案读取失败"); file >> plan; }
        plan["name_zh"] = "Mirage A 默认烟";
        plan["sybz"] = 1;
        plan["standing_image_file"] = "images/standing/mirage/test.webp";
        plan["standing_image_url"] = nullptr;
        plan["recommended_throw_time"] = "1:02";
        plan["usage_count_3m"] = 12;
        plan["usage_rate_3m"] = 2.5;
        plan["usage_count_total"] = 99;
        plan["recent_throws_30d"] = nullptr;
        plan["source_url"] = "https://nades.ai/zh/mirage/smoke/test";
        plan["verification"] = "source_read_not_game_tested";
        plan["details_complete"] = true;
        { std::ofstream file(root / "t.json"); file << plan.dump(); }
    }
    { std::ofstream file(root / "bad.json"); file << "{}"; }
    auto gsi = std::make_shared<weapon::GsiReceiver>();
    weapon::GsiConfig gsi_config; gsi_config.enabled = true; gsi_config.port = unused_port(); gsi_config.ttl_ms = 700;
    expect(gsi_config.port && gsi->start(gsi_config),"生产GSI回环接收器启动");
    grenade_web::Server server;
    grenade_web::Config config; config.bind_address = "127.0.0.1"; config.port = 0; config.plans_root = utf8(root);
    expect(server.start(config,gsi),"注入共享GSI启动网页，不初始化Runtime或设备");
    const auto started = server.snapshot();
    if (!started.running || !started.port) return 1;
    expect(started.urls == std::vector<std::string>{"http://127.0.0.1:" + std::to_string(started.port) + "/"},"实际端口和可用网址可查询");
    expect(get(started.port,"/").status == 404,"手机选择入口已移除");
    const auto page = get(started.port,"/obs-menu");
    expect(page.status == 200 && page.body.find("<html") != std::string::npos &&
        page.headers.find("Cache-Control: no-store") != std::string::npos &&
        page.headers.find("Content-Length: " + std::to_string(page.body.size())) != std::string::npos,
        "OBS内嵌菜单GET成功，响应无缓存且长度按实际字节计算");
    expect(page.body.find("radar-bar") != std::string::npos &&
        page.body.find("/radar/position.json") != std::string::npos &&
        page.body.find("radar-verify") != std::string::npos &&
        page.body.find("/radar/last-frame.jpg") != std::string::npos &&
        page.body.find("const centerX=detected?Number(value.radar_x):width/2") != std::string::npos,
        "OBS内嵌菜单必须包含出生点/附近道具与雷达验证区");
    {
        const auto debug = page.body.find("id=\"debug-backdrop\"");
        const auto radar = page.body.find("id=\"radar-verify\"");
        const auto batch = page.body.find("id=\"batch-acquire\"");
        const auto calibration = page.body.find("id=\"cal-open\"");
    expect(page.body.find("id=\"debug-open\"") != std::string::npos &&
            page.body.find("id=\"debug-panel\"") != std::string::npos &&
            debug != std::string::npos && radar != std::string::npos && debug < radar &&
            batch != std::string::npos && batch > debug &&
            calibration != std::string::npos && calibration > debug &&
            page.body.find("/reference/aim-preview.jpg") != std::string::npos,
        "OBS内嵌菜单的雷达验证与采集标定进入调试菜单，主界面保留推荐，瞄点卡片使用预览图");
    expect(page.body.find("id=\"only-common\"") != std::string::npos &&
        page.body.find("state.onlyCommon") != std::string::npos,
        "OBS内嵌菜单必须提供 sybz=1 常用筛选");
    expect(page.body.find("id=\"only-inventory\"") != std::string::npos &&
        page.body.find("state.stationRadar?.maps?.[map]?.[team]?.plans?.[plan?.id]") != std::string::npos &&
        page.body.find("state.inventorySynced") != std::string::npos &&
        page.body.find(".card-inv") != std::string::npos &&
        page.body.find("当前背包暂无可用投掷物") != std::string::npos,
        "OBS内嵌菜单背包过滤必须使用正确 stationRadar.maps 层级并区分未同步与空背包");
    }
    const auto waiting = get(started.port,"/context.json").json();
    expect(waiting.is_object() && !waiting.value("valid",true) && waiting.value("map",std::string("old")).empty() &&
        waiting.value("team",std::string("old")).empty() && waiting.value("remaining_ms",1)==0,"无GSI时明确等待，不猜地图或阵营");
    const auto catalog = get(started.port,"/catalog.json").json();
    expect(catalog.is_array() && catalog.size()==3,"正式库包含空语音口令方案，坏文件不进入清单");
    if (catalog.is_array()) for (const auto& item : catalog) {
        expect(item.contains("id") && item.contains("name") && item.contains("map") && item.contains("team") &&
            !item.contains("actions") && !item.contains("notes"),
            "清单只有白名单显示字段，不提供本机文件路径或动作内容");
        const auto id = item.value("id",std::string{});
        expect(item.value("team",std::string("bad")) == (id=="t.json" ? "T" : id=="ct.json" ? "CT" : ""),
            "方案阵营只由名称明确来源编号识别");
        if (id=="t.json") {
            expect(item.value("sybz",-1)==1 && item.value("name_zh",std::string{})=="Mirage A 默认烟" &&
                item.value("standing_image_file",std::string{})==
                    "images/standing/mirage/test.webp" &&
                item["standing_image_url"].is_null() && item.value("usage_count_3m",-1)==12 &&
                item.value("usage_rate_3m",0.0)==2.5 && item.value("usage_count_total",-1)==99 &&
                item["recent_throws_30d"].is_null() &&
                item.value("recommended_throw_time",std::string{})=="1:02" &&
                item.value("verification",std::string{})=="source_read_not_game_tested",
                "清单必须暴露新包 sybz/usage/standing 字段并保留实际 null");
        } else {
            expect(item.size()==4,"无来源元数据的旧方案清单保持原字段集合");
        }
    }
    const auto timestamp = utc_seconds();
    expect(post_context(gsi_config.port,timestamp,"de_mirage","T"),"实际回环HTTP向共享GSI发送本地T状态");
    const auto t = get(started.port,"/context.json").json();
    expect(t.is_object() && t.value("valid",false) && t.value("map",std::string{})=="de_mirage" &&
        t.value("team",std::string{})=="T" && t.value("remaining_ms",0)>0 && t.value("remaining_ms",701)<=700,
        "网页直接读取共享GSI的地图、阵营和源剩余期限");
    std::this_thread::sleep_for(25ms);
    const auto later = get(started.port,"/context.json").json();
    expect(later.is_object() && later.value("remaining_ms",701)<t.value("remaining_ms",0),"网页读取不延长GSI有效期");
    expect(post_context(gsi_config.port,timestamp+1,"de_mirage","CT",true,0),"本地死亡且新秒换边输入成功");
    const auto ct = get(started.port,"/context.json").json();
    expect(ct.is_object() && ct.value("team",std::string{})=="CT" && ct.value("epoch",std::string{})==t.value("epoch",std::string("old")) &&
        ct.value("generation",std::string{})!=t.value("generation",std::string{}) && !gsi->snapshot().valid,
        "死亡仍显示己方阵营，换边更新展示代际且不改变武器有效性");
    expect(post_context(gsi_config.port,timestamp+2,"de_mirage","T"),"新秒恢复T输入成功");
    std::this_thread::sleep_for(25ms);
    const auto restored = get(started.port,"/context.json").json();
    expect(restored.is_object() && restored.value("team",std::string{})=="T" &&
        restored.value("generation",std::string{})!=t.value("generation",std::string{}),"T到CT再T不能恢复旧详情连续性");
    expect(post_context(gsi_config.port,timestamp+3,"de_mirage","CT",false),"旁观目标输入已被接收");
    const auto spectator = get(started.port,"/context.json").json();
    expect(spectator.is_object() && !spectator.value("valid",true) && spectator.value("team",std::string("old")).empty(),
        "身份不符不采用旁观目标阵营");
    expect(post_context(gsi_config.port,timestamp+3,"de_mirage","T"),"本地身份恢复");
    std::this_thread::sleep_for(750ms);
    const auto expired = get(started.port,"/context.json").json();
    expect(expired.is_object() && !expired.value("valid",true) && expired.value("remaining_ms",1)==0 &&
        expired.value("map",std::string("old")).empty() && expired.value("team",std::string("old")).empty(),"源TTL到期清空地图和阵营");
    expect(http_exchange(started.port,"POST /context.json HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n").status==405,
        "非选择接口不接受POST");
    expect(get(started.port,"/../config.ini").status==404 && get(started.port,"/catalog.json?path=../config.ini").status==404,
        "任意路径和查询参数不能读取文件");
    expect(http_exchange(started.port,"GET /context.json HTTP/1.1\r\nHost: localhost\r\nContent-Length: 1\r\n\r\nx").status==400,
        "只读GET不接受请求体");
    expect(http_exchange(started.port,"GET / HTTP/1.1\r\nX-Fill: " + std::string(9000,'x') + "\r\n\r\n").status==431,
        "超限请求头有界拒绝");
    Socket slow{connect_to(started.port)};
    const std::string incomplete = "GET /context.json HTTP/1.1\r\nHost: ";
    send(slow.value,incomplete.data(),static_cast<int>(incomplete.size()),0);
    std::this_thread::sleep_for(20ms);
    const auto before_stop = Clock::now(); server.stop();
    expect(!server.snapshot().running && Clock::now()-before_stop < 500ms,"停止打断未完成请求并回收工作线程");
    expect(server.start(config,gsi),"同一网页对象可以重新启动");
    const auto restarted = get(server.snapshot().port,"/context.json").json();
    expect(restarted.is_object() && restarted.value("generation",std::string{})!=expired.value("generation",std::string{}),
        "服务重启生成新的展示身份");
    server.stop();
    expect(post_context(gsi_config.port,timestamp+4,"de_mirage","T") && gsi->map_snapshot().valid,"网页停止不关闭共享GSI");
    catalog_limits(root,gsi);
    capture_context_tests(root);
    selection_snapshot_type_tests(root);
    selection_tests(root);
    video_sync_tests(root);
    radar_endpoints(root,gsi,gsi_config.port);
    radar_color_menu(root);
    gsi->stop();
    auto invalid = config; invalid.bind_address = "203.0.113.8";
    expect(!server.start(invalid,gsi) && !server.snapshot().error.empty(),"公开地址绑定在创建监听前拒绝");
    expect(!server.start(config,nullptr),"缺少共享GSI不能启动隐藏接收器");
    // 测试根目录包含雷达缓存子目录；remove_all只清理本用例独立run目录。
    std::filesystem::remove_all(root);
    return failures ? 1 : 0;
}
