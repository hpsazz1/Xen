#ifndef RADAR_SERVICE_H
#define RADAR_SERVICE_H

#include "radar/anchors.h"
#include "radar/assist.h"
#include "radar/calibration.h"
#include "radar/movement_anchors.h"
#include "radar/position.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <opencv2/core.hpp>

namespace radar {
enum class RoundPhase { UNKNOWN, WARMUP, FREEZETIME, LIVE, OVER };
const char* round_phase_name(RoundPhase phase) noexcept;
RoundPhase round_phase_from_name(const std::string& name) noexcept;

struct Config {
    bool enabled = false;
    std::string cache_root = "cache/radar";
    std::string hud_fingerprint = "2560x1440;roi=10,10,479,479;hud=1.25;scale=0.40";
    double spawn_radius_units = 80.0;
    double spawn_margin_units = 25.0;
    double nearby_radius_units = 150.0;
    int freezetime_delay_ms = 500;
    int request_timeout_ms = 3000;
    int position_max_age_ms = 3000;
    // 由现有 counts_per_pixel_x 与 2560/90° 估算；实际以一次一维标定为准。
    double counts_per_degree = 12.0;
    int coarse_max_steps = 3;
    double coarse_tolerance_deg = 1.0;
    int coarse_frame_timeout_ms = 250;
};

struct Request {
    std::uint64_t id = 0;
    std::string reason; // spawn / coarse
    std::chrono::steady_clock::time_point created_at{};
};

struct FrameMetadata {
    std::uint64_t request_id = 0;
    std::string map, team;
    std::int64_t captured_at_ns = 0;
};

struct UploadReply {
    bool valid = false;
    std::string reason;
    int spawn_slot = 0;
    std::string confidence;
};

class Service final : public Assist {
public:
    explicit Service(Config config);
    ~Service() override;
    Service(const Service&) = delete;
    Service& operator=(const Service&) = delete;

    // 读取 anchors.json / spawns.json / calibrations.json；缺失不阻止服务启动。
    bool load(std::string& error);
    // 每次 /context.json 或 /radar/position.json 先同步游戏上下文。
    void update_game(const std::string& map, const std::string& team, RoundPhase phase,
                     std::chrono::steady_clock::time_point now,
                     bool local_alive = true, bool carries_c4 = false,
                     std::optional<int> round_number = std::nullopt);
    // 辅机菜单服务保存设置，OBS 重连时读取。相同值幂等，未知值拒绝且不改变已有选择。
    bool set_self_color(std::string_view color);
    std::string self_color() const;
    // 重置自动学习结果，手选颜色在换图和换局后仍有效。
    void reset_self_color_lock();
    // 插件轮询 `/context.json` 时取当前请求；过期请求自动作废。
    std::optional<Request> active_request(std::chrono::steady_clock::time_point now);
    // 主机上传的原始 JPEG。检测/标定/出生点/附近匹配都在此处完成。
    UploadReply submit_frame(const std::vector<std::uint8_t>& jpeg, const FrameMetadata& metadata,
                             std::chrono::steady_clock::time_point now);
    // 非阻塞单槽流水线：网络线程写入最新帧立即返回（丢弃积压旧帧），后台工作线程执行检测与发布。
    void start_async_worker();
    void stop_async_worker() noexcept;
    UploadReply submit_frame_async(std::vector<std::uint8_t> jpeg, FrameMetadata metadata,
                                   std::chrono::steady_clock::time_point now);
    std::uint64_t async_dropped_frames() const noexcept;
    std::optional<Position> latest(std::chrono::steady_clock::time_point now) const;
    std::string position_json(std::chrono::steady_clock::time_point now) const;
    // 采集站位时记录的雷达坐标到方案映射（只读缓存文件）。
    std::string station_radar_json() const;
    std::string context_json(std::chrono::steady_clock::time_point now);
    // 最近一次上传的原始JPEG；用于OBS菜单验证时显示检测点，不写日志、不落盘。
    std::vector<std::uint8_t> last_frame() const;
    // 只读诊断：把最近上传帧与当前检测/位置快照保存到 cache_root/frame-samples，
    // 不改检测判定、标定、门禁或控制输出；由显式诊断入口触发。
    bool export_frame_snapshot(std::string& frame_path,std::string& metadata_path,
                               std::string& error) const;
    // 用户确认/否定当前号位后写回 spawns.json，并更新内存出生点表。
    bool set_spawn_verified(const std::string& map, const std::string& team, int slot,
                            bool verified, std::string& error);
    // 采集瞄点图时记录当时的雷达位置，供后续自动推荐/回溯；只读快照，不产生输入。
    bool record_capture_note(const std::string& plan_id, std::string& error);

    // 两点标定：slot 从内置出生点表取世界坐标，rx/ry 来自雷达帧检测。
    bool calibrate(const std::string& map, const std::string& team,
                   int first_slot, double first_rx, double first_ry,
                   int second_slot, double second_rx, double second_ry,
                   std::optional<std::pair<int,std::pair<double,double>>> third,
                   Calibration& result, std::string& error);
    // 手动世界坐标标定（支持 T/CT 混合两点或任意已知站位）。
    bool calibrate_points(const std::string& map, const CalibrationPoint& first,
                          const CalibrationPoint& second,
                          const std::optional<CalibrationPoint>& third,
                          Calibration& result, std::string& error);
    bool spawn_point(const std::string& map, const std::string& team, int slot,
                     SpawnPoint& point) const;

    std::optional<YawReading> latest_yaw() override;
    std::optional<YawReading> request_yaw(std::chrono::milliseconds timeout) override;
    std::optional<Position> latest_position() override;
    std::optional<ConfirmedSpawn> confirmed_spawn() override;
    bool requires_spawn_confirmation() override;
    bool in_freezetime() const noexcept override;
    bool teammate_in_front_cone() const noexcept;
    std::vector<MovementAnchor> movement_anchors() const;
    bool reload_movement_anchors(std::string& error);

private:
    UploadReply process_frame(const std::vector<std::uint8_t>& jpeg, const FrameMetadata& metadata,
                              std::chrono::steady_clock::time_point now, std::uint64_t revision);
    void clear_pending_locked();
    bool expired_locked(std::chrono::steady_clock::time_point now) const;
    void save_calibrations_locked() const;
    void reset_self_color_locked();
    void load_cached_background_locked(const std::string& map_key);
    void save_cached_background_file(const std::string& map_key, const cv::Mat& bg) const;
    bool needs_background_sample_locked(const std::string& map_key, const cv::Size& size,
                                        std::chrono::steady_clock::time_point now) const;
    bool prepare_background_samples_locked(const std::string& map_key, const cv::Mat& gray,
                                           std::chrono::steady_clock::time_point now,
                                           std::vector<cv::Mat>& samples_out,
                                           bool& should_save_out);
    static cv::Mat compute_p25_background(const std::vector<cv::Mat>& samples);
    void update_background_sample(const std::string& map_key, const cv::Mat& gray,
                                  std::chrono::steady_clock::time_point now);
    void publish_latest_snapshot_locked() noexcept;
    void record_self_color_vote_locked(int b, int g, int r);
    void observe_alternate_color_locked(int b, int g, int r);
    void observe_freeze_spawn_locked(const cv::Mat& frame, const Position& position,
                                     std::chrono::steady_clock::time_point now, int cone_slot);
    std::optional<Position> latest_locked(std::chrono::steady_clock::time_point now) const;
    bool spawn_available_locked(std::chrono::steady_clock::time_point now) const;

    Config config_;
    mutable std::mutex mutex_;
    mutable std::condition_variable condition_;
    Library library_;
    std::vector<MovementAnchor> movement_anchors_;
    std::map<std::string,Calibration> calibrations_; // key: 归一化地图名
    std::string library_error_;
    std::string map_, team_;
    RoundPhase phase_ = RoundPhase::UNKNOWN;
    bool local_alive_ = true;
    std::chrono::steady_clock::time_point freezetime_since_{};
    std::chrono::steady_clock::time_point last_context_{};
    bool spawn_request_issued_ = false;
    // 投票仅限当回合冻结期。锁存后不再重投，解冻后由离位证据撤销。
    struct FreezeSpawn {
        SpawnPoint point;
        int votes = 0;
        std::chrono::steady_clock::time_point sampled_at{};
    };
    FreezeSpawn freeze_spawn_;
    std::optional<ConfirmedSpawn> confirmed_spawn_;
    std::optional<int> round_number_;
    std::uint64_t spawn_generation_ = 0;
    int departure_votes_ = 0;
    bool carries_c4_ = false;
    std::string c4_marker_;
    std::uint64_t request_sequence_ = 0;
    std::optional<Request> pending_;
    Position latest_;
    std::chrono::steady_clock::time_point latest_received_{};
    std::uint64_t latest_request_id_ = 0;
    std::uint64_t frame_sequence_ = 0;
    std::vector<std::uint8_t> last_frame_;
    bool has_latest_ = false;
    struct LatestSnapshot {
        Position position;
        std::chrono::steady_clock::time_point received_at{};
        bool has_latest = false;
        std::string map;
        std::string team;
    };
    std::atomic<std::shared_ptr<const LatestSnapshot>> latest_snapshot_;
    std::atomic<bool> teammate_in_front_cone_{false};
    std::atomic<std::int64_t> teammate_cone_updated_ns_{0};

    // 多玩家局内静态底图（按地图独立维护）与自身颜色自动锁定状态。
    struct ColorVoteCluster {
        double b = 0, g = 0, r = 0;
        int votes = 0;
    };
    std::string bg_map_;
    std::string last_nonempty_map_;
    std::deque<cv::Mat> bg_samples_;
    cv::Mat bg_gray_;
    bool bg_saved_to_disk_ = false;
    std::chrono::steady_clock::time_point last_bg_sample_time_{};
    std::string self_color_mode_ = "auto";
    // 在 JPEG 入队时绑定选择，防止切色前正在排队或检测的旧帧回写。
    std::atomic<std::uint64_t> color_revision_{0};
    bool self_color_locked_ = false;
    bool warmup_color_dirty_ = false;
    bool lobby_returned_dirty_ = false;
    double self_color_b_ = 0, self_color_g_ = 0, self_color_r_ = 0;
    std::vector<ColorVoteCluster> color_votes_;
    int total_color_votes_ = 0;
    int alt_color_streak_ = 0;
    double alt_color_b_ = 0, alt_color_g_ = 0, alt_color_r_ = 0;

    // 局部 ROI 追踪状态（稳定追踪且非定期全图校验帧时启用，丢检/切图/换局自动复位回全图）。
    bool roi_track_valid_ = false;
    double roi_track_x_ = 0, roi_track_y_ = 0;
    int roi_last_candidates_ = 0;
    std::string roi_track_map_;
    std::chrono::steady_clock::time_point roi_track_time_{};
    std::uint64_t roi_frames_since_full_ = 0;

    // 非阻塞最新帧单槽后台检测队列（覆盖旧帧、丢弃积压）。
    struct PendingFrame {
        std::vector<std::uint8_t> jpeg;
        FrameMetadata metadata;
        std::chrono::steady_clock::time_point received_at{};
        std::uint64_t revision = 0;
    };
    void async_worker_loop() noexcept;
    mutable std::mutex async_mutex_;
    std::condition_variable async_cv_;
    std::optional<PendingFrame> async_pending_;
    std::thread async_worker_;
    bool async_stopping_ = false;
    std::uint64_t async_dropped_frames_ = 0;
};
}

#endif
