#ifndef GRENADE_WEB_SERVER_INTERNAL_H
#define GRENADE_WEB_SERVER_INTERNAL_H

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
#include "debug_session/debug_session.h"
#include "radar/radar.h"
#include "radar/service.h"
#include "weapon/weapon.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace grenade_web::detail {

using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;

inline constexpr std::size_t kMaximumHeader = 8192;
inline constexpr std::size_t kMaximumBody = 1024;
inline constexpr std::size_t kMaximumSyncBody = 4096;
inline constexpr std::size_t kMaximumRadarFrameBody = 256 * 1024;
inline constexpr std::size_t kMaximumRadarCalibrationBody = 4096;
inline constexpr std::size_t kMaximumRadarVerifyBody = 4096;
inline constexpr std::size_t kMaximumTeleportBody = 4096;
inline constexpr std::size_t kMaximumResponse = 8 * 1024 * 1024;
inline constexpr std::size_t kMaximumCatalogEntries = 8192;
inline constexpr std::size_t kMaximumPlanBytes = 16 * 1024 * 1024;
inline constexpr std::size_t kMaximumCatalogBytes = 32 * 1024 * 1024;
inline constexpr auto kCatalogTimeout = std::chrono::milliseconds(5000);
inline constexpr auto kRequestTimeout = std::chrono::seconds(5);
inline constexpr auto kCaptureHeartbeat = std::chrono::seconds(1);
inline constexpr std::size_t kMaximumCapturePlan = 1024 * 1024;
inline constexpr std::size_t kMaximumSyncQueue = 16;
inline constexpr std::size_t kMaximumSyncMarkers = 64;
inline constexpr std::int64_t kMaximumSyncRoundTripNs = 2000000000;

struct ScopedSocket {
    SOCKET value = INVALID_SOCKET;
    ~ScopedSocket() {
        if (value != INVALID_SOCKET) closesocket(value);
    }
};

class CatalogLimit final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct ConsolePose {
    bool has_position = false, has_angles = false;
    double x = 0, y = 0, z = 0;
    double yaw = 0, pitch = 0, roll = 0;
};

bool nonblocking(SOCKET socket);
bool private_address(unsigned long network_address) noexcept;
std::vector<std::string> local_urls(const Config& config, std::uint16_t port);
std::string sha256(std::string_view bytes);
bool capture_hotkey_conflicts(const AppConfig& config, int virtual_key);
std::int64_t sync_steady_ns() noexcept;
bool sync_identifier(const Json& document, const char* key);
bool sync_stamp(const Json& document, const char* key, std::int64_t& result);
bool sync_mapped_time(std::int64_t source_paint, std::int64_t source_send,
                      std::int64_t auxiliary_received, std::int64_t half_round_trip,
                      std::int64_t& mapped) noexcept;
std::string_view trim(std::string_view value);
std::string decode_plan_id(std::string_view value);
std::string read_resource(const std::filesystem::path& path,
                          std::size_t maximum, Clock::time_point deadline);
int request_target(std::string_view request, std::string& method,
                   std::string& target, std::string& body);
std::string query_value(std::string_view target, std::string_view name);
ConsolePose parse_console_pose(const std::string& notes);
std::string spawn_team(const std::string& name, const std::string& team);
std::string utc_timestamp();

} // namespace grenade_web::detail

namespace grenade_web {

struct Server::Impl {
    using Json = detail::Json;
    using Clock = detail::Clock;

    mutable std::mutex mutex;
    std::mutex catalog_mutex;
    std::mutex marks_mutex;
    std::mutex auto_hud_mutex;
    std::uint64_t hud_spawn_generation = 0;
    Json auto_hud = Json{{"schema_version",1},{"matched",false},{"auto_selected",false},
        {"position_matched",false},{"position_distance",0.0},{"selected",false},
        {"spawn",false},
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
    std::atomic_bool color_changed{false};
    std::thread worker;
    SOCKET listener = INVALID_SOCKET;
    bool winsock = false;
    std::string prefix;
    std::uint64_t generation = 0;
    std::uint64_t color_revision = 0;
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

    // 同步、上下文、雷达颜色与批量采集 (server_radar_batch.cpp)
    void clear_sync_locked() noexcept;
    std::string sync_unavailable_locked(Clock::time_point now) const;
    std::string sync_status_json();
    std::pair<int,std::string> video_sync(const std::string& body, std::int64_t received);
    void publish_capture_locked(std::shared_ptr<const debug_session::Snapshot> selection,
                                bool available, const std::string& reason, Clock::time_point now);
    std::string selection_key() const;
    std::filesystem::path radar_color_path() const;
    void restore_radar_color();
    void set_radar_color(const Json& body);
    weapon::MapSnapshot update_context(std::uint64_t* generation_out = nullptr);
    bool reference_updated_since(const std::filesystem::path& path,
                                 std::optional<std::filesystem::file_time_type> before_time,
                                 std::uintmax_t before_size, Clock::time_point deadline);
    bool wait_selected_plan(const std::string& plan_id, Clock::time_point deadline);
    void batch_fail(const std::string& reason);
    void batch_loop() noexcept;
    std::pair<int,std::string> start_batch(Clock::time_point deadline);
    std::string batch_status_json();
    std::string context_json();
    std::string capture_context_json(Clock::time_point request_deadline, bool standing = false);

    // 清单、复核标记、参考图与选点状态 (server_catalog.cpp)
    std::string selection_json();
    std::filesystem::path marks_path() const;
    Json read_marks();
    std::string marks_json();
    std::string set_mark(const Json& body);
    std::filesystem::path name_fixes_path() const;
    Json read_name_fixes();
    std::string name_fixes_json();
    std::string set_name_fix(const Json& body);
    void check_hud_spawn_locked(const std::optional<radar::ConfirmedSpawn>& spawn);
    void clear_auto_hud_locked();
    std::string auto_hud_json();
    std::string set_auto_hud(const Json& body);
    std::filesystem::path catalog_path(const std::string& id, Clock::time_point deadline);
    std::pair<std::string,std::string> reference_resource(
        const std::string& id, const std::string& kind,
        Clock::time_point deadline, const std::string& expected_revision = {});
    std::pair<int,std::string> select_plan(const std::string& body, Clock::time_point deadline);
    static bool plan_teleport_command(const std::filesystem::path& path, std::string& command);
    std::filesystem::path plan_reference_path(const std::filesystem::path& plan_path) const;
    bool refresh_catalog(Clock::time_point request_deadline, std::string* catalog_out = nullptr);

    // HTTP 请求分发与事件循环 (server.cpp)
    bool wait_socket(SOCKET socket, bool writing, Clock::time_point deadline);
    void respond(SOCKET client, int status, std::string_view content_type, std::string_view body,
                 Clock::time_point deadline, std::string_view cache_control = "no-store",
                 bool keep_alive = false);
    static bool request_wants_keep_alive(std::string_view request) noexcept;
    bool handle(SOCKET client);
    void run() noexcept;
};

} // namespace grenade_web

#endif // GRENADE_WEB_SERVER_INTERNAL_H
