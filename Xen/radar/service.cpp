#include "radar/service_internal.h"
#include "log/log.h"
#include "radar/detector.h"
#include "radar/radar.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <limits>
#include <utility>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

namespace radar {
namespace {
using service_detail::BombMarker;
using service_detail::Json;
using service_detail::SpawnEvidence;
using service_detail::bomb_near;
using service_detail::dense_identity;
using service_detail::nearby_json;
using service_detail::player_color;
using service_detail::position_fields_json;
using service_detail::spawn_color_support;
using Clock = std::chrono::steady_clock;
constexpr auto kFreezeSampleGap = std::chrono::milliseconds(500);
constexpr int kFreezeVotes = 3;
} // namespace

Service::Service(Config config) : config_(std::move(config)) {
    Log::register_module("radar", LogLevel::INFO);
    // OBS插件用request_id是否大于上次已抓请求来决定是否抓帧；Xen进程重启若从0
    // 重新编号，插件会长期忽略新请求，导致"雷达不可用或抓帧超时"。
    // 以steady_clock微秒作为同一系统启动内的单调起点，保证跨进程重启仍递增。
    request_sequence_ = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}
Service::~Service() {
    stop_async_worker();
}
void Service::start_async_worker() {
    std::lock_guard lock(async_mutex_);
    if (async_worker_.joinable()) return;
    async_stopping_ = false;
    async_worker_ = std::thread([this] { async_worker_loop(); });
}
void Service::stop_async_worker() noexcept {
    std::thread worker;
    {
        std::lock_guard lock(async_mutex_);
        async_stopping_ = true;
        async_pending_.reset();
        worker = std::move(async_worker_);
    }
    async_cv_.notify_all();
    if (worker.joinable()) worker.join();
}
void Service::async_worker_loop() noexcept {
    for (;;) {
        PendingFrame item;
        {
            std::unique_lock lock(async_mutex_);
            async_cv_.wait(lock, [this] { return async_stopping_ || async_pending_.has_value(); });
            if (async_stopping_ && !async_pending_) return;
            item = std::move(*async_pending_);
            async_pending_.reset();
        }
        try {
            (void)process_frame(item.jpeg, item.metadata, item.received_at, item.revision);
        } catch (...) {
            LOG_WARN("radar", "异步雷达检测线程捕获未预期异常，已跳过当前帧");
        }
    }
}
UploadReply Service::submit_frame_async(std::vector<std::uint8_t> jpeg, FrameMetadata metadata,
                                        Clock::time_point now) {
    const auto revision=color_revision_.load();
    bool has_worker = false;
    {
        std::lock_guard lock(async_mutex_);
        has_worker = async_worker_.joinable() && !async_stopping_;
        if (has_worker) {
            if (async_pending_.has_value()) ++async_dropped_frames_;
            async_pending_ = PendingFrame{std::move(jpeg), std::move(metadata), now, revision};
        }
    }
    if (!has_worker) {
        return process_frame(jpeg, metadata, now, revision);
    }
    async_cv_.notify_one();
    UploadReply reply;
    reply.valid = true;
    reply.reason = "queued";
    return reply;
}
std::uint64_t Service::async_dropped_frames() const noexcept {
    std::lock_guard lock(async_mutex_);
    return async_dropped_frames_;
}
void Service::update_game(const std::string& map, const std::string& team, RoundPhase phase,
                          Clock::time_point now, bool local_alive, bool carries_c4,
                          std::optional<int> round_number) {
    const auto normalized_map = normalize_map_name(map);
    const auto normalized_team = normalize_team(team);
    std::lock_guard lock(mutex_);
    // 旧 GSI 缺回合号时，超过网页上下文最大租期且没有任何游戏心跳，不能
    // 把断流两侧的两个冻结阶段视为同一回合。雷达帧或购买界面遮挡不影响心跳。
    const bool interrupted = phase == RoundPhase::FREEZETIME && phase_ == phase &&
        (!round_number || !round_number_) && now-last_context_>std::chrono::seconds(10);
    last_context_ = now;
    const bool changed = interrupted || map_ != normalized_map || team_ != normalized_team ||
        local_alive_ != local_alive || (round_number && round_number_ && round_number != round_number_);
    if (changed || phase != phase_) {
        if (changed || phase_ != RoundPhase::FREEZETIME || phase != RoundPhase::LIVE)
            confirmed_spawn_.reset();
        if (changed || !local_alive) {
            latest_.teammate_in_front_cone = false;
            teammate_cone_valid_at_ns_.store(0, std::memory_order_release);
        }
        departure_votes_ = 0;
        c4_marker_.clear();
        freeze_spawn_ = {};
        alt_color_streak_ = 0;
        if (phase == RoundPhase::FREEZETIME) {
            spawn_request_issued_ = false;
            roi_track_valid_ = false;
            freezetime_since_ = now;
        }
    }
    if (round_number || map_ != normalized_map) round_number_ = round_number;
    local_alive_ = local_alive;
    carries_c4_ = carries_c4 && local_alive && normalized_team == "T";
    if (phase != RoundPhase::FREEZETIME || phase_ != phase) spawn_request_issued_ = false;
    if (!map_.empty() && normalized_map.empty()) {
        lobby_returned_dirty_ = true;
    }
    const bool map_switched = !normalized_map.empty() && !last_nonempty_map_.empty() &&
        normalized_map != last_nonempty_map_;
    const bool entering_formal_phase = phase == RoundPhase::FREEZETIME || phase == RoundPhase::LIVE;
    const bool lobby_new_match_reset = lobby_returned_dirty_ && entering_formal_phase &&
        (!round_number || *round_number <= 0);
    const bool warmup_dirty_reset = warmup_color_dirty_ && entering_formal_phase;
    const bool warmup_transition = (phase == RoundPhase::WARMUP && phase_ != RoundPhase::WARMUP &&
        phase_ != RoundPhase::UNKNOWN) ||
        (phase_ == RoundPhase::WARMUP && entering_formal_phase) ||
        warmup_dirty_reset || lobby_new_match_reset;
    if (map_switched) {
        reset_self_color_locked();
        bg_map_.clear();
        bg_samples_.clear();
        bg_gray_.release();
        bg_saved_to_disk_ = false;
        last_bg_sample_time_ = {};
        roi_track_valid_ = false;
        roi_last_candidates_ = 0;
        roi_frames_since_full_ = 0;
        roi_track_map_.clear();
        load_cached_background_locked(normalized_map);
    } else if (warmup_transition) {
        if (warmup_dirty_reset || lobby_new_match_reset) {
            LOG_INFO("radar", "进入正式阶段 phase={}，清除热身期/上局残留自动锁色与投票并重新学习",
                     round_phase_name(phase));
        }
        reset_self_color_locked();
    }
    if (!normalized_map.empty()) {
        last_nonempty_map_ = normalized_map;
        if (entering_formal_phase) lobby_returned_dirty_ = false;
    }
    if (phase_ != phase || map_ != normalized_map || team_ != normalized_team) {
        LOG_INFO("radar", "雷达游戏上下文变化 map={}->{} team={}->{} phase={}->{} alive={} carries_c4={}",
                 map_, normalized_map, team_, normalized_team,
                 round_phase_name(phase_), round_phase_name(phase), local_alive_, carries_c4_);
        map_ = normalized_map;
        team_ = normalized_team;
        phase_ = phase;
    }
}
bool Service::set_self_color(std::string_view color) {
    if (color!="auto" && !player_color(color)) return false;
    std::lock_guard lock(mutex_);
    if (self_color_mode_==color) return true;
    const auto previous = self_color_mode_;
    self_color_mode_=color;
    reset_self_color_locked();
    clear_pending_locked();
    spawn_request_issued_=false;
    last_frame_.clear();
    has_latest_=false;
    latest_request_id_=0;
    publish_latest_snapshot_locked();
    condition_.notify_all();
    LOG_INFO("radar", "雷达本人颜色模式切换 {}->{} rev={} locked={}",
             previous, self_color_mode_, color_revision_.load(), self_color_locked_);
    return true;
}
std::string Service::self_color() const {
    std::lock_guard lock(mutex_);
    return self_color_mode_;
}
void Service::reset_self_color_lock() {
    std::lock_guard lock(mutex_);
    reset_self_color_locked();
}
void Service::reset_self_color_locked() {
    ++color_revision_;
    c4_marker_.clear();
    departure_votes_=0;
    confirmed_spawn_.reset();
    freeze_spawn_ = {};
    self_color_locked_ = false;
    warmup_color_dirty_ = false;
    lobby_returned_dirty_ = false;
    self_color_b_ = self_color_g_ = self_color_r_ = 0;
    latest_.self_color_locked = false;
    latest_.teammate_in_front_cone = false;
    if (const auto* selected=player_color(self_color_mode_)) {
        self_color_locked_=true;
        latest_.self_color_locked = true;
        self_color_b_=selected->bgr[0];
        self_color_g_=selected->bgr[1];
        self_color_r_=selected->bgr[2];
    }
    publish_latest_snapshot_locked();
    color_votes_.clear();
    total_color_votes_ = 0;
    alt_color_streak_ = 0;
    alt_color_b_ = alt_color_g_ = alt_color_r_ = 0;
    roi_track_valid_ = false;
    roi_last_candidates_ = 0;
    roi_frames_since_full_ = 0;
}
void Service::record_self_color_vote_locked(int b, int g, int r) {
    if (self_color_mode_ != "auto" || !local_alive_) return;
    if (b == 0 && g == 0 && r == 0) return;
    const auto dist = [](double b1, double g1, double r1, double b2, double g2, double r2) {
        const double db = b1 - b2, dg = g1 - g2, dr = r1 - r2;
        return std::sqrt(db * db + dg * dg + dr * dr);
    };
    if (self_color_locked_) {
        if (dist(self_color_b_, self_color_g_, self_color_r_, b, g, r) <= 65.0) {
            // CS2 雷达图标颜色为恒定 UI 纯色；锁色后冻结核心 BGR，禁止 EMA 在重叠帧把锁色渐进拖偏至相邻颜色。
            alt_color_streak_ = 0;
        }
        return;
    }
    bool merged = false;
    for (auto& cluster : color_votes_) {
        if (dist(cluster.b, cluster.g, cluster.r, b, g, r) <= 55.0) {
            const double w = static_cast<double>(cluster.votes);
            cluster.b = (cluster.b * w + b) / (w + 1.0);
            cluster.g = (cluster.g * w + g) / (w + 1.0);
            cluster.r = (cluster.r * w + r) / (w + 1.0);
            ++cluster.votes;
            merged = true;
            break;
        }
    }
    if (!merged && color_votes_.size() < 8) {
        color_votes_.push_back({static_cast<double>(b), static_cast<double>(g), static_cast<double>(r), 1});
    }
    ++total_color_votes_;
    if (phase_ == RoundPhase::WARMUP) {
        warmup_color_dirty_ = true;
    }
    for (const auto& cluster : color_votes_) {
        if (cluster.votes >= 3 && cluster.votes * 5 >= total_color_votes_ * 3) {
            self_color_locked_ = true;
            self_color_b_ = cluster.b;
            self_color_g_ = cluster.g;
            self_color_r_ = cluster.r;
            alt_color_streak_ = 0;
            LOG_INFO("radar", "已通过视野光锥锁定本局自身图标颜色 BGR=({:.0f},{:.0f},{:.0f}) votes={}/{}",
                self_color_b_, self_color_g_, self_color_r_, cluster.votes, total_color_votes_);
            break;
        }
    }
}
void Service::observe_alternate_color_locked(int b, int g, int r) {
    if (self_color_mode_ != "auto" || !local_alive_) return;
    if (std::hypot(alt_color_b_-b,alt_color_g_-g,alt_color_r_-r)>60.0) alt_color_streak_=0;
    alt_color_b_=b;
    alt_color_g_=g;
    alt_color_r_=r;
    if (++alt_color_streak_>=5) {
        LOG_INFO("radar", "检测到连续异色强视野光锥，自动解除旧自身颜色锁重新学习 old=({:.0f},{:.0f},{:.0f}) alt=({},{},{})",
                 self_color_b_, self_color_g_, self_color_r_, b, g, r);
        reset_self_color_locked();
        record_self_color_vote_locked(b,g,r);
    }
}
// 白尖或圆心暂时不可用时，必须看到原位色块减少及异位成片锁色，不能凭空白判走。
static bool moved_color_disk(const cv::Mat& frame, double x, double y, const cv::Vec3d& color) {
    if (spawn_color_support(frame,x,y,color)>=70) return false;
    for (int row=std::max(10,static_cast<int>(y)-60);row<frame.rows-10 && row<=y+60;row+=5) {
        for (int col=std::max(10,static_cast<int>(x)-60);col<frame.cols-10 && col<=x+60;col+=5) {
            if (std::hypot(col-x,row-y)<12 ||
                cv::norm(cv::Vec3d(frame.at<cv::Vec3b>(row,col))-color)>62) continue;
            if (spawn_color_support(frame,col,row,color)>=145) return true;
        }
    }
    return false;
}
void Service::observe_freeze_spawn_locked(const cv::Mat& frame, const Position& position,
                                          Clock::time_point now, int cone_slot) {
    if (!local_alive_ || !self_color_locked_ ||
        position.map != map_ || position.team != team_ || now < freezetime_since_) {
        freeze_spawn_ = {};
        return;
    }
    const auto cal = calibrations_.find(map_);
    const auto map_it = library_.spawns.find(map_);
    if (cal == calibrations_.end() || !cal->second.valid || map_it == library_.spawns.end() ||
        !map_it->second.contains(team_)) {
        freeze_spawn_ = {};
        return;
    }
    const cv::Vec3d color(self_color_b_,self_color_g_,self_color_r_);
    const auto& spawns = map_it->second.at(team_);
    BombMarker bomb;
    if (team_=="T") {
        for (const auto& [slot,point] : spawns) {
            const cv::Point center(cvRound(world_to_radar_x(cal->second,point.x)),
                                   cvRound(world_to_radar_y(cal->second,point.y)));
            const auto found = bomb_near(frame,center,2);
            if (found.contrast>bomb.contrast) bomb=found;
        }
        // 掉落点在玩家前方，可能已经在全部出生圆盘以外。
        if (!bomb.contrast && !spawns.empty()) {
            const auto& p=spawns.begin()->second;
            bomb=bomb_near(frame,{cvRound(world_to_radar_x(cal->second,p.x)),
                                  cvRound(world_to_radar_y(cal->second,p.y))},65);
        }
        if (bomb.contrast) {
            const double gap=cv::norm(bomb.color-color);
            c4_marker_=bomb.ground ? "ground" : gap<=62 ? "self" : gap>=86 ? "teammate" : "unknown";
        }
    }
    if (phase_!=RoundPhase::FREEZETIME || (confirmed_spawn_ && self_color_mode_=="auto")) return;
    // C4 横框可能先于全部玩家出现。矩形本身就超过圆盘最低面积，
    // 即使对应旧锁色，也必须在框外再看见独立圆弧才能参与号位投票。
    if (c4_marker_=="self") {
        int arc=0;
        for (const int dy : {-8,8})
            for (int dx=-4;dx<=4;++dx)
                if (cv::norm(cv::Vec3d(frame.at<cv::Vec3b>(bomb.center.y+dy,bomb.center.x+dx))-color)<=62)
                    ++arc;
        if (arc<4) {
            confirmed_spawn_.reset();
            freeze_spawn_={};
            return;
        }
    }
    SpawnEvidence evidence;
    for (const auto& [slot,point] : spawns) {
        const auto x=world_to_radar_x(cal->second,point.x);
        const auto y=world_to_radar_y(cal->second,point.y);
        int support = spawn_color_support(frame,x,y,color);
        // 仅同色且仍有原色弧的背包可以补偿深屏和字样。队友和白色落包永远不加票。
        if (c4_marker_=="self" && std::hypot(x-bomb.center.x,y-bomb.center.y)<=2.5 && support>=50)
            support+=carries_c4_ ? 48 : 32;
        evidence.observe(slot,support);
    }
    // 至少看见约四分之一圆盘并有独立可见区域；在密集出生点被队友圆盘半遮挡（仅露月牙弧 >= 24px）时，
    // 若未遮挡的白色视野光锥已明确指向同一号位（cone_slot == evidence.slot），允许联合确认该出生号位。
    const bool cone_corroborated = cone_slot != 0 && evidence.slot == cone_slot &&
        evidence.best >= 24 && evidence.best - evidence.second >= std::max(6, evidence.best / 10);
    if ((!evidence.distinct() && !cone_corroborated) || (cone_slot && evidence.slot!=cone_slot) ||
        std::any_of(spawns.begin(),spawns.end(),
                    [](const auto& pair){return !pair.second.verified;})) {
        // 手选在冻结期间只认可当前仍可辨认的圆盘。完全挡住时先撤销再重新投票。
        confirmed_spawn_.reset();
        freeze_spawn_ = {};
        return;
    }
    if (confirmed_spawn_ && confirmed_spawn_->slot==evidence.slot) return;
    confirmed_spawn_.reset();
    const auto* winner = &spawns.at(evidence.slot);
    const bool consecutive = freeze_spawn_.point.slot == winner->slot &&
        now > freeze_spawn_.sampled_at && now-freeze_spawn_.sampled_at <= kFreezeSampleGap;
    const int votes = consecutive ? std::min(kFreezeVotes,freeze_spawn_.votes+1) : 1;
    freeze_spawn_ = {*winner,votes,now};
    if (votes == kFreezeVotes) {
        double spacing = std::numeric_limits<double>::infinity();
        for (const auto& [slot,point] : spawns) {
            if (slot!=winner->slot)
                spacing = std::min(spacing,std::hypot(point.x-winner->x,point.y-winner->y));
        }
        confirmed_spawn_ = ConfirmedSpawn{map_,team_,winner->slot,winner->x,winner->y,
            ++spawn_generation_,std::isfinite(spacing) ? spacing/2 : 0};
        LOG_INFO("radar", "出生号位已确认 map={} team={} slot={} gen={} mode={} c4={}",
                 map_, team_, winner->slot, spawn_generation_, self_color_mode_, c4_marker_);
    }
}
bool Service::expired_locked(Clock::time_point now) const {
    return pending_ && now - pending_->created_at >
        std::chrono::milliseconds(std::max(100,config_.request_timeout_ms));
}
void Service::clear_pending_locked() { pending_.reset(); }
std::optional<Request> Service::active_request(Clock::time_point now) {
    std::lock_guard lock(mutex_);
    if (expired_locked(now)) {
        clear_pending_locked();
        if (phase_ == RoundPhase::FREEZETIME) spawn_request_issued_ = true;
    }
    if (phase_ == RoundPhase::FREEZETIME && !spawn_request_issued_ && !pending_ &&
        now - freezetime_since_ >= std::chrono::milliseconds(std::max(0,config_.freezetime_delay_ms))) {
        spawn_request_issued_ = true;
        pending_ = Request{++request_sequence_,"spawn",now};
    }
    if (phase_ != RoundPhase::FREEZETIME && pending_ && pending_->reason == "spawn")
        clear_pending_locked();
    return pending_;
}
UploadReply Service::submit_frame(const std::vector<std::uint8_t>& jpeg, const FrameMetadata& metadata,
                                  Clock::time_point now) {
    return process_frame(jpeg,metadata,now,color_revision_.load());
}
UploadReply Service::process_frame(const std::vector<std::uint8_t>& jpeg, const FrameMetadata& metadata,
                                  Clock::time_point now, std::uint64_t revision) {
    const auto superseded = [] { return UploadReply{false,"雷达颜色已切换，忽略旧帧"}; };
    if (revision!=color_revision_) return superseded();
    UploadReply reply;
    Position position;
    position.map = normalize_map_name(metadata.map);
    position.team = normalize_team(metadata.team);
    cv::Mat frame = jpeg.empty() ? cv::Mat{} : cv::imdecode(jpeg,cv::IMREAD_COLOR);
    if (frame.empty()) {
        position.reason = "雷达帧解码失败或为空";
        std::lock_guard lock(mutex_);
        if (revision!=color_revision_) return superseded();
        if (self_color_mode_!="auto" && phase_==RoundPhase::FREEZETIME) confirmed_spawn_.reset();
        freeze_spawn_ = {};
        c4_marker_.clear();
        position.frame_seq = ++frame_sequence_;
        if (!jpeg.empty()) last_frame_ = jpeg;
        if (metadata.request_id && pending_ && pending_->id == metadata.request_id) clear_pending_locked();
        latest_ = std::move(position);
        latest_received_ = now;
        latest_request_id_ = metadata.request_id;
        has_latest_ = true;
        publish_latest_snapshot_locked();
        condition_.notify_all();
        reply.reason = latest_.reason;
        return reply;
    }
    cv::Mat bg_snapshot;
    DetectOptions detect_options;
    detect_options.allow_multi_candidate = true;
    bool need_bg_sample = false;
    std::string eff_map;
    std::vector<std::pair<int,cv::Point2d>> spawn_points;
    {
        std::lock_guard lock(mutex_);
        if (revision!=color_revision_) return superseded();
        eff_map = position.map.empty() ? map_ : position.map;
        need_bg_sample = needs_background_sample_locked(eff_map, frame.size(), now);
        if (!bg_gray_.empty() && bg_gray_.size() == frame.size()) bg_snapshot = bg_gray_;
        if (self_color_locked_) {
            detect_options.has_self_color = true;
            detect_options.self_color_b = self_color_b_;
            detect_options.self_color_g = self_color_g_;
            detect_options.self_color_r = self_color_r_;
        }
        if (self_color_mode_=="auto" && !confirmed_spawn_ &&
            phase_==RoundPhase::FREEZETIME && local_alive_ && map_==eff_map &&
                   (position.team.empty() || position.team==team_)) {
            const auto cal=calibrations_.find(map_);
            const auto map=library_.spawns.find(map_);
            if (cal!=calibrations_.end() && cal->second.valid &&
                map!=library_.spawns.end() && map->second.contains(team_)) {
                for (const auto& [slot,p] : map->second.at(team_))
                    spawn_points.emplace_back(slot,cv::Point2d(world_to_radar_x(cal->second,p.x),
                                                               world_to_radar_y(cal->second,p.y)));
            }
        }
        constexpr std::uint64_t kFullCheckInterval = 48;
        constexpr std::int64_t kRoiMaxAgeMs = 250;
        const bool roi_fresh = roi_track_valid_ && roi_track_map_ == eff_map &&
            std::chrono::duration_cast<std::chrono::milliseconds>(now - roi_track_time_).count() <= kRoiMaxAgeMs;
        const bool stable_track = self_color_locked_ || roi_last_candidates_ == 1;
        if (roi_fresh && stable_track && roi_frames_since_full_ + 1 < kFullCheckInterval) {
            detect_options.has_roi_hint = true;
            detect_options.roi_center_x = roi_track_x_;
            detect_options.roi_center_y = roi_track_y_;
            detect_options.roi_size = 240;
            ++roi_frames_since_full_;
        } else {
            roi_frames_since_full_ = 0;
        }
    }
    if (need_bg_sample) {
        cv::Mat frame_gray;
        cv::cvtColor(frame, frame_gray, cv::COLOR_BGR2GRAY);
        if (!eff_map.empty()) update_background_sample(eff_map, frame_gray, now);
        std::lock_guard lock(mutex_);
        if (revision!=color_revision_) return superseded();
        if (!bg_gray_.empty() && bg_gray_.size() == frame.size()) bg_snapshot = bg_gray_;
    }
    if (!bg_snapshot.empty()) detect_options.background_gray = &bg_snapshot;
    const auto identity=dense_identity(frame,bg_snapshot,spawn_points);
    if (identity.color && !detect_options.has_self_color) {
        detect_options.has_self_color=true;
        detect_options.self_color_b=identity.color->bgr[0];
        detect_options.self_color_g=identity.color->bgr[1];
        detect_options.self_color_r=identity.color->bgr[2];
    }
    auto detection = detect_self(frame, detect_options);
    std::lock_guard lock(mutex_);
    if (revision!=color_revision_) return superseded();
    const bool conflict=identity.color && self_color_locked_ &&
        cv::norm(identity.color->bgr-cv::Vec3d(self_color_b_,self_color_g_,self_color_r_))>80;
    if (conflict || (identity.dense && !identity.color && !self_color_locked_)) {
        detection.valid=false;
        detection.reason="密集出生，等待本人光锥和颜色确认";
    }
    if (detection.valid && detection.refined) {
        roi_track_valid_ = true;
        roi_track_x_ = detection.circle_x;
        roi_track_y_ = detection.circle_y;
        roi_last_candidates_ = detection.candidate_players;
        roi_track_map_ = eff_map;
        roi_track_time_ = now;
    } else {
        roi_track_valid_ = false;
        roi_last_candidates_ = 0;
        roi_frames_since_full_ = 0;
    }
    position.frame_seq = ++frame_sequence_;
    if (!jpeg.empty()) last_frame_ = jpeg;
    if (position.map.empty()) position.map = map_;
    if (position.team.empty()) position.team = team_;
    if (metadata.request_id && pending_ && pending_->id == metadata.request_id) clear_pending_locked();

    // 仅在本地玩家存活时更新颜色锁与换局自动纠偏，避免死亡观战期把观战队友颜色误锁成自己。
    // 冻结期的普通白尖可能属于队友，不能用它纠正旧锁。只有独立的双侧锥边
    // 与同一号位的唯一圆盘连续吻合才允许纠正。手选颜色不参与自动学习。
    const bool freeze = phase_ == RoundPhase::FREEZETIME;
    const auto agrees_with_bomb = [&](const cv::Vec3d& candidate, double cx, double cy) {
        if (!freeze || !carries_c4_) return true;
        // 冷启动时不能凭背包猜颜色。光锥与本人背包的彩色外框应相互印证。
        const auto cal=calibrations_.find(map_);
        const auto map=library_.spawns.find(map_);
        if (cal==calibrations_.end() || !cal->second.valid || map==library_.spawns.end() ||
            !map->second.contains(team_)) return false;
        for (const auto& [slot,point] : map->second.at(team_)) {
            const double x=world_to_radar_x(cal->second,point.x);
            const double y=world_to_radar_y(cal->second,point.y);
            if (!point.verified || std::hypot(cx-x,cy-y)>8) continue;
            const auto marker=bomb_near(frame,{cvRound(x),cvRound(y)},2);
            if (marker.contrast && !marker.ground && cv::norm(marker.color-candidate)<=62) return true;
        }
        return false;
    };
    if (freeze && self_color_mode_=="auto" && self_color_locked_ && !confirmed_spawn_) {
        if (conflict && agrees_with_bomb(identity.color->bgr,identity.center.x,identity.center.y)) {
            const auto& seed=identity.color->bgr;
            observe_alternate_color_locked(cvRound(seed[0]),cvRound(seed[1]),cvRound(seed[2]));
        } else {
            alt_color_streak_=0;
        }
    } else if (self_color_mode_=="auto" && local_alive_ && !confirmed_spawn_ &&
        (!freeze || (!self_color_locked_ && now >= freezetime_since_ &&
        position.map == map_ && position.team == team_))) {
        if (identity.dense) {
            if (identity.color && agrees_with_bomb(identity.color->bgr,identity.center.x,identity.center.y)) {
                const auto& seed=identity.color->bgr;
                record_self_color_vote_locked(cvRound(seed[0]),cvRound(seed[1]),cvRound(seed[2]));
            }
        } else if (detection.valid && detection.refined && detection.fov_cone_confident &&
                   agrees_with_bomb({double(detection.marker_b),double(detection.marker_g),double(detection.marker_r)},
                                    detection.circle_x,detection.circle_y)) {
            record_self_color_vote_locked(detection.marker_b, detection.marker_g, detection.marker_r);
        } else if (self_color_locked_ && detection.refined && detection.alt_cone_detected && !carries_c4_) {
            observe_alternate_color_locked(detection.alt_cone_b,detection.alt_cone_g,detection.alt_cone_r);
        }
    }

    // 手选必须有同色新证据。长时间无帧后不能用第一帧续期旧确认。
    if (self_color_mode_!="auto" && confirmed_spawn_ &&
        now-latest_received_>std::chrono::milliseconds(config_.position_max_age_ms)) {
        confirmed_spawn_.reset();
        freeze_spawn_={};
    }
    c4_marker_.clear();
    if (freeze || (confirmed_spawn_ && team_=="T"))
        observe_freeze_spawn_locked(frame,position,now,identity.cone_slot);
    if (phase_ == RoundPhase::LIVE && confirmed_spawn_ && position.map==map_ && position.team==team_) {
        // 圆盘直径约 20px。白尖缺失时也能用锁色圆盘的迁移判断离位。
        // 购买菜单等全遮挡没有新位置，不能单独成为离位证据。
        const auto& cal = calibrations_.at(map_);
        const double x = world_to_radar_x(cal,confirmed_spawn_->x);
        const double y = world_to_radar_y(cal,confirmed_spawn_->y);
        const bool away = detection.valid && detection.refined && detection.self_color_matched
            ? std::hypot(detection.circle_x-x,detection.circle_y-y)>3.0
            : moved_color_disk(frame,x,y,{self_color_b_,self_color_g_,self_color_r_});
        departure_votes_ = away ? departure_votes_+1 : 0;
        if (departure_votes_>=2) confirmed_spawn_.reset();
    }
    position.candidate_players = detection.candidate_players;
    position.fov_cone_score = detection.fov_cone_score;
    position.teammates = std::move(detection.teammates);
    position.teammate_in_front_cone = detection.teammate_in_front_cone;
    position.self_color_locked = self_color_locked_;
    position.self_color_b = static_cast<int>(std::lround(self_color_b_));
    position.self_color_g = static_cast<int>(std::lround(self_color_g_));
    position.self_color_r = static_cast<int>(std::lround(self_color_r_));
    if (!detection.valid) {
        // 自动锁色在 LIVE 对局中且小地图仍在正常渲染（candidate_players > 0，非全屏遮挡）时，
        // 若同图同阵营存活且上次有效坐标距今不超过 600ms，保留上次有效位置与真实时间戳
        // （age_ms 自然递增，绝不伪造刷新），避免瞬时单帧抖动误报雷达位置无效。
        constexpr auto kTransientHoldWindow = std::chrono::milliseconds(600);
        const bool hold_transient = self_color_mode_ == "auto" &&
            phase_ == RoundPhase::LIVE && detection.candidate_players > 0 &&
            has_latest_ && latest_.valid && local_alive_ &&
            latest_.map == map_ && latest_.team == team_ &&
            (now - latest_received_) <= kTransientHoldWindow;
        if (hold_transient) {
            latest_.candidate_players = detection.candidate_players;
            latest_.fov_cone_score = detection.fov_cone_score;
            latest_.self_color_locked = self_color_locked_;
            latest_request_id_ = metadata.request_id;
            publish_latest_snapshot_locked();
            condition_.notify_all();
            reply.reason = detection.reason;
            return reply;
        }
        position.reason = detection.reason;
        latest_ = std::move(position);
        latest_received_ = now;
        latest_request_id_ = metadata.request_id;
        has_latest_ = true;
        publish_latest_snapshot_locked();
        condition_.notify_all();
        reply.reason = latest_.reason;
        return reply;
    }
    position.detected = true;
    position.radar_x = detection.circle_x;
    position.radar_y = detection.circle_y;
    const double formal_yaw_screen = (detection.refined && detection.fit_tip_valid)
        ? detection.fit_yaw_screen_deg : detection.yaw_screen_deg;
    position.yaw_screen_deg = formal_yaw_screen;
    position.yaw_game_deg = wrap_degrees(90.0 - formal_yaw_screen);
    position.raw_circle_x = detection.raw_circle_x;
    position.raw_circle_y = detection.raw_circle_y;
    position.anchor_corrected = detection.anchor_corrected;
    position.tip_x = detection.tip_x;
    position.tip_y = detection.tip_y;
    position.pair_distance = detection.pair_distance;
    position.circle_area = detection.circle_area;
    position.white_area = detection.white_area;
    position.circle_count = detection.circle_count;
    position.white_count = detection.white_count;
    position.pair_count = detection.pair_count;
    position.marker_b = detection.marker_b;
    position.marker_g = detection.marker_g;
    position.marker_r = detection.marker_r;
    position.refined = detection.refined;
    position.fit_circle_x = detection.fit_circle_x;
    position.fit_circle_y = detection.fit_circle_y;
    position.fit_radius = detection.fit_radius;
    position.fit_residual = detection.fit_residual;
    position.fit_edges = detection.fit_edges;
    position.fit_anchor_x = detection.fit_anchor_x;
    position.fit_anchor_y = detection.fit_anchor_y;
    position.fit_reference_x = detection.fit_reference_x;
    position.fit_reference_y = detection.fit_reference_y;
    position.fit_tip_valid = detection.fit_tip_valid;
    position.fit_tip_x = detection.fit_tip_x;
    position.fit_tip_y = detection.fit_tip_y;
    position.fit_yaw_screen_deg = detection.fit_yaw_screen_deg;
    const auto calibration = calibrations_.find(position.map);
    if (calibration == calibrations_.end() || !calibration->second.valid) {
        position.reason = calibration != calibrations_.end() && !calibration->second.error.empty()
            ? calibration->second.error : "该地图尚未标定雷达，请先在OBS菜单完成两点标定";
        latest_ = std::move(position);
        latest_received_ = now;
        latest_request_id_ = metadata.request_id;
        has_latest_ = true;
        publish_latest_snapshot_locked();
        condition_.notify_all();
        reply.reason = latest_.reason;
        return reply;
    }
    if (!detection.refined) {
        // 新地图标定以真实图标锚点 fit_anchor 为统一参考；未通过亚像素圆边缘
        // 拟合质量门禁的帧不能退回旧彩色质心参考，必须明确拒绝位置输出。
        position.reason = "亚像素圆/白尖锚点拟合未通过质量门禁，拒绝输出位置";
        latest_ = std::move(position);
        latest_received_ = now;
        latest_request_id_ = metadata.request_id;
        has_latest_ = true;
        publish_latest_snapshot_locked();
        condition_.notify_all();
        reply.reason = latest_.reason;
        return reply;
    }
    if (!local_alive_ && !self_color_locked_) {
        position.valid = false;
        position.teammate_in_front_cone = false;
        position.reason = "死亡观战期跳过未锁色定位";
        latest_ = std::move(position);
        latest_received_ = now;
        latest_request_id_ = metadata.request_id;
        has_latest_ = true;
        publish_latest_snapshot_locked();
        condition_.notify_all();
        reply.reason = latest_.reason;
        return reply;
    }
    position.valid = true;
    position.world_x = radar_to_world_x(calibration->second,position.radar_x);
    position.world_y = radar_to_world_y(calibration->second,position.radar_y);
    const auto spawn = match_spawn(library_,position.map,position.team,position.world_x,
        position.world_y,config_.spawn_radius_units,config_.spawn_margin_units);
    position.spawn_slot = spawn.valid ? spawn.slot : 0;
    position.spawn_confidence = spawn.confidence;
    position.spawn_reason = spawn.reason;
    position.spawn_distance_units = spawn.distance_units;
    position.spawn_margin_units = spawn.margin_units;
    double current_z = std::numeric_limits<double>::quiet_NaN();
    if (spawn.valid) {
        const auto& slots = library_.spawns[position.map][position.team];
        const auto point = slots.find(spawn.slot);
        if (point != slots.end()) {
            current_z = point->second.z;
            position.has_candidate = true;
            position.candidate_x = point->second.x;
            position.candidate_y = point->second.y;
            position.candidate_z = point->second.z;
        }
    }
    position.nearby = find_nearby(library_,position.map,position.team,position.world_x,
        position.world_y,current_z,position.spawn_slot,config_.nearby_radius_units,5);
    reply.valid = true;
    reply.spawn_slot = position.spawn_slot;
    reply.confidence = position.spawn_confidence;
    latest_ = std::move(position);
    latest_received_ = now;
    latest_request_id_ = metadata.request_id;
    has_latest_ = true;
    publish_latest_snapshot_locked();
    condition_.notify_all();
    return reply;
}
void Service::publish_latest_snapshot_locked() noexcept {
    const bool cone_active = has_latest_ && latest_.valid && latest_.teammate_in_front_cone;
    const std::int64_t cone_ns = cone_active
        ? std::chrono::duration_cast<std::chrono::nanoseconds>(
              latest_received_.time_since_epoch()).count()
        : 0;
    teammate_cone_valid_at_ns_.store(cone_ns > 0 ? cone_ns : 0, std::memory_order_release);
    try {
        auto snap = std::make_shared<LatestSnapshot>();
        snap->position = latest_;
        snap->received_at = latest_received_;
        snap->has_latest = has_latest_;
        snap->map = map_;
        snap->team = team_;
        latest_snapshot_.store(std::move(snap), std::memory_order_release);
    } catch (...) {}
}
std::optional<Position> Service::latest_locked(Clock::time_point now) const {
    if (!has_latest_) {
        Position empty;
        empty.map=map_;
        empty.team=team_;
        empty.reason = "尚无雷达位置，等待本人确认";
        return empty;
    }
    auto result = latest_;
    result.age_ms = std::max<std::int64_t>(0,
        std::chrono::duration_cast<std::chrono::milliseconds>(now - latest_received_).count());
    if (result.valid && result.age_ms > config_.position_max_age_ms) {
        result.valid = false;
        result.reason = "雷达位置已过期，请重新抓帧";
    }
    return result;
}
std::optional<Position> Service::latest(Clock::time_point now) const {
    if (const auto snap = latest_snapshot_.load(std::memory_order_acquire)) {
        if (!snap->has_latest) {
            Position empty;
            empty.map = snap->map;
            empty.team = snap->team;
            empty.reason = "尚无雷达位置，等待本人确认";
            return empty;
        }
        auto result = snap->position;
        result.age_ms = std::max<std::int64_t>(0,
            std::chrono::duration_cast<std::chrono::milliseconds>(now - snap->received_at).count());
        if (result.valid && result.age_ms > config_.position_max_age_ms) {
            result.valid = false;
            result.reason = "雷达位置已过期，请重新抓帧";
        }
        return result;
    }
    std::lock_guard lock(mutex_);
    return latest_locked(now);
}
std::string Service::position_json(Clock::time_point now) const {
    std::lock_guard lock(mutex_);
    const auto position = latest_locked(now);
    Json spawn_map = Json::array();
    bool verified_spawns = false;
    if (position) {
        const auto calibration = calibrations_.find(position->map);
        const auto map_it = library_.spawns.find(position->map);
        if (calibration != calibrations_.end() && calibration->second.valid &&
            map_it != library_.spawns.end()) {
            const auto team_it = map_it->second.find(position->team);
            if (team_it != map_it->second.end()) {
                // 只有整组出生点均已核准时才替换冻结期推荐，未校全的地图保留实测路径。
                verified_spawns = position->map == map_ && position->team == team_ && !team_it->second.empty();
                for (const auto& [slot,point] : team_it->second) {
                    verified_spawns = verified_spawns && point.verified;
                    const auto rx = world_to_radar_x(calibration->second,point.x);
                    const auto ry = world_to_radar_y(calibration->second,point.y);
                    if (std::isfinite(rx) && std::isfinite(ry))
                        spawn_map.push_back({{"slot",slot},{"x",rx},{"y",ry}});
                }
            }
        }
    }
    Json result = position_fields_json(position ? *position : Position{});
    result["self_color"]=self_color_mode_;
    result["self_color_generation"]=std::to_string(color_revision_.load());
    if (!position) result["reason"] = "尚无雷达位置";
    // 单独发布菜单建议，绝不把号位的静态坐标写进 Position 或 UploadReply。
    // 未确认时显式返回 0，阻止菜单把开局第一帧误检的队友当作本人的出生点。
    if (spawn_available_locked(now)) {
        const auto& point = *confirmed_spawn_;
        result["freeze_spawn"] = {{"slot",point.slot},{"x",point.x},{"y",point.y},
                                  {"binding_radius",point.binding_radius},{"generation",std::to_string(point.generation)}};
        result["map"] = point.map;
        result["team"] = point.team;
    } else if (verified_spawns && phase_!=RoundPhase::WARMUP) {
        result["freeze_spawn"] = {{"slot",0}};
    }
    result["c4_marker"] = c4_marker_;
    result["carries_c4"] = carries_c4_;
    result["spawn_map"] = std::move(spawn_map);
    result["nearby"] = position ? nearby_json(position->nearby) : Json::array();
    return result.dump();
}
std::string Service::context_json(Clock::time_point now) {
    const auto request = active_request(now);
    std::lock_guard lock(mutex_);
    const auto position = latest_locked(now);
    Json request_json = Json(nullptr);
    if (request) request_json = {{"id",request->id},{"reason",request->reason},
        {"age_ms",std::chrono::duration_cast<std::chrono::milliseconds>(now - request->created_at).count()}};
    Json radar_json{{"available",position && position->valid},
        {"reason",position ? position->reason : std::string("尚无雷达位置")},
        {"age_ms",position ? position->age_ms : 0}};
    return Json{{"valid",!map_.empty()},{"map",map_},{"team",team_},
        {"self_color",self_color_mode_},{"self_color_generation",std::to_string(color_revision_.load())},
        {"round_phase",round_phase_name(phase_)},
        {"radar_request",request_json},{"radar",radar_json},
        {"enabled",config_.enabled}}.dump();
}
std::optional<YawReading> Service::latest_yaw() {
    const auto position = latest(Clock::now());
    if (!position || !position->valid) return std::nullopt;
    return YawReading{position->yaw_screen_deg,position->yaw_game_deg,position->map,
        position->team,position->age_ms};
}
std::optional<Position> Service::latest_position() {
    return latest(Clock::now());
}
bool Service::spawn_available_locked(Clock::time_point now) const {
    if (!confirmed_spawn_) return false;
    if (self_color_mode_=="auto") return true;
    if (!has_latest_ || latest_.map!=map_ || latest_.team!=team_ ||
        now-latest_received_>std::chrono::milliseconds(config_.position_max_age_ms)) return false;
    // 冻结期由同色圆盘逐帧复核。解冻后短暂遮挡只暂停使用，仍在原位才能恢复。
    return phase_==RoundPhase::FREEZETIME || (latest_.valid && !departure_votes_);
}
std::optional<ConfirmedSpawn> Service::confirmed_spawn() {
    std::lock_guard lock(mutex_);
    return spawn_available_locked(Clock::now()) ? confirmed_spawn_ : std::nullopt;
}
bool Service::requires_spawn_confirmation() {
    std::lock_guard lock(mutex_);
    if (phase_==RoundPhase::WARMUP) return false;
    const auto cal=calibrations_.find(map_);
    const auto map=library_.spawns.find(map_);
    if (cal==calibrations_.end() || !cal->second.valid ||
        map==library_.spawns.end() || !map->second.contains(team_)) return false;
    const auto& slots=map->second.at(team_);
    return !slots.empty() && std::all_of(slots.begin(),slots.end(),
        [](const auto& entry){return entry.second.verified;});
}
bool Service::in_freezetime() const noexcept {
    std::lock_guard lock(mutex_);
    return phase_ == RoundPhase::FREEZETIME;
}
bool Service::teammate_in_front_cone() const noexcept {
    const std::int64_t updated_ns = teammate_cone_valid_at_ns_.load(std::memory_order_acquire);
    if (updated_ns <= 0) return false;
    const std::int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        Clock::now().time_since_epoch()).count();
    const std::int64_t age_ns = now_ns - updated_ns;
    constexpr int kMaxConeAgeMs = 800;
    const int effective_max_ms = std::clamp(config_.position_max_age_ms, 1, kMaxConeAgeMs);
    const std::int64_t max_age_ns = static_cast<std::int64_t>(effective_max_ms) * 1'000'000LL;
    return age_ns >= 0 && age_ns <= max_age_ns;
}
std::vector<MovementAnchor> Service::movement_anchors() const {
    std::lock_guard lock(mutex_);
    return movement_anchors_;
}
bool Service::reload_movement_anchors(std::string& error) {
    std::vector<MovementAnchor> loaded;
    if (!load_movement_anchors(std::filesystem::u8path(config_.cache_root), loaded, error))
        return false;
    std::lock_guard lock(mutex_);
    movement_anchors_ = std::move(loaded);
    return true;
}
std::vector<std::uint8_t> Service::last_frame() const {
    std::lock_guard lock(mutex_);
    return last_frame_;
}
std::optional<YawReading> Service::request_yaw(std::chrono::milliseconds timeout) {
    const auto created = Clock::now();
    std::unique_lock lock(mutex_);
    const auto id = ++request_sequence_;
    pending_ = Request{id,"coarse",created};
    const auto deadline = created + std::max(std::chrono::milliseconds(1),timeout);
    while (Clock::now() < deadline) {
        // 菜单或对局期间 OBS 主动出帧（request_id 为 0）；跳过偶发单帧检测失败，
        // 直到收到请求之后且通过亚像素门禁的有效帧，避免单个噪声帧直接打断水平对齐。
        if (condition_.wait_until(lock,deadline,[&] {
                return has_latest_ && latest_received_ > created &&
                    latest_.valid && latest_.refined;
            })) break;
    }
    if (!has_latest_ || latest_received_ <= created || !latest_.valid || !latest_.refined) {
        // 粗转是低频请求，雷达 worker 可能刚好在请求窗口内没有新有效帧；只要
        // 最近一帧仍然很新且有效，就允许用它做一次粗转，超过 750ms 仍按过期拒绝。
        if (pending_ && pending_->id == id) clear_pending_locked();
        const auto now = Clock::now();
        if (has_latest_ && now - latest_received_ <= std::chrono::milliseconds(750)) {
            const auto position = latest_locked(now);
            if (position && position->valid)
                return YawReading{position->yaw_screen_deg,position->yaw_game_deg,position->map,
                    position->team,position->age_ms};
        }
        return std::nullopt;
    }
    if (pending_ && pending_->id == id) clear_pending_locked();
    const auto position = latest_locked(Clock::now());
    if (!position || !position->valid) return std::nullopt;
    return YawReading{position->yaw_screen_deg,position->yaw_game_deg,position->map,
        position->team,position->age_ms};
}
}
