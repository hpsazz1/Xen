#include "grenade_web/server_internal.h"
#include "config/config.h"
#include "movement/timeline.h"
#include "log/log.h"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <limits>
#include <set>

namespace grenade_web::detail {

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

} // namespace grenade_web::detail

namespace grenade_web {

using namespace detail;

void Server::Impl::clear_sync_locked() noexcept {
    const auto discarded = static_cast<std::uint64_t>(sync_queue.size());
    sync_discarded_records += std::min(discarded,std::numeric_limits<std::uint64_t>::max() - sync_discarded_records);
    sync_queue.clear(); sync_markers.clear();
}

std::string Server::Impl::sync_unavailable_locked(Clock::time_point now) const {
    if (!state.running || stopping) return "同步服务未运行";
    if (sync_conflict) return "F7已被Xen控制占用，Ctrl+F7视频打点未启用";
    if (!sync_available) return sync_reason.empty() ? "详细运行记录未就绪" : sync_reason;
    if (sync_heartbeat == Clock::time_point{} || now < sync_heartbeat || now >= sync_heartbeat + kCaptureHeartbeat)
        return "App录制心跳已过期";
    return {};
}

std::string Server::Impl::sync_status_json() {
    std::lock_guard lock(mutex);
    const auto reason = sync_unavailable_locked(Clock::now());
    return Json{{"available",reason.empty()},{"reason",reason},{"shortcut","Ctrl+F7"},
        {"pending_records",sync_queue.size()},{"discarded_records",sync_discarded_records}}.dump();
}

std::pair<int,std::string> Server::Impl::video_sync(const std::string& body, std::int64_t received) {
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
void Server::Impl::publish_capture_locked(
        std::shared_ptr<const debug_session::Snapshot> selection,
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

std::string Server::Impl::selection_key() const {
    return prefix + "-" + std::to_string(generation) + "-" + std::to_string(color_revision);
}

// 和菜单的复核标记保存在同一目录，OBS 重启、清理浏览器缓存或地图切换不重置选择。
std::filesystem::path Server::Impl::radar_color_path() const {
    return std::filesystem::u8path(config.plans_root).parent_path() / "radar-self-color.json";
}

void Server::Impl::restore_radar_color() {
    std::string color="auto";
    const auto path=radar_color_path();
    std::error_code ec;
    if (std::filesystem::file_size(path,ec)<=128 && !ec) {
        std::ifstream input(path,std::ios::binary);
        const auto saved=Json::parse(input,nullptr,false);
        if (saved.is_object() && saved.contains("color") && saved["color"].is_string())
            color=saved["color"].get<std::string>();
    }
    if (!radar->set_self_color(color)) radar->set_self_color("auto");
    LOG_INFO("grenade_web", "已恢复雷达本人颜色设置 color={} path={}", radar->self_color(), path.string());
}

void Server::Impl::set_radar_color(const Json& body) {
    if (!radar) throw std::runtime_error("雷达未启用");
    if (!body.is_object() || !body.contains("color") || !body["color"].is_string())
        throw std::runtime_error("请选择我的雷达颜色");
    const auto color=body["color"].get<std::string>();
    if (color!="auto" && color!="yellow" && color!="blue" && color!="green" &&
        color!="orange" && color!="purple") throw std::runtime_error("不支持的雷达颜色");
    update_context();
    {
        std::lock_guard lock(mutex);
        if (!body.contains("generation") || body["generation"]!=selection_context)
            throw std::runtime_error("菜单已更新，请重新选择颜色");
    }
    if (radar->self_color()==color) return;
    const auto path=std::filesystem::absolute(radar_color_path());
    std::filesystem::create_directories(path.parent_path());
    wchar_t temporary[MAX_PATH]{};
    if (!GetTempFileNameW(path.parent_path().c_str(),L"xrc",0,temporary))
        throw std::runtime_error("无法创建雷达颜色设置文件");
    std::ofstream output(temporary,std::ios::binary|std::ios::trunc);
    output << Json{{"color",color}}.dump() << '\n';
    output.close();
    if (!output || !MoveFileExW(temporary,path.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temporary);
        throw std::runtime_error("雷达颜色保存失败，保留原设置");
    }
    if (!radar->set_self_color(color)) throw std::runtime_error("雷达未接受所选颜色");
    LOG_INFO("grenade_web", "已保存并应用雷达本人颜色 color={} path={}", color, path.string());
    // 旧页面的选择和 HUD 可能在改色后才到达，即使两个颜色对应同一出生号也须换代。
    std::scoped_lock lock(mutex,auto_hud_mutex);
    ++color_revision;
    selection_context=selection_key();
    selection_request.reset();
    selection_state="idle"; selection_reason.clear();
    capture_selection.reset();
    color_changed.store(true);
    clear_auto_hud_locked();
}

void Server::Impl::update_context() {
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
        std::scoped_lock lock(mutex,auto_hud_mutex);
        selection_context = selection_key();
        clear_auto_hud_locked();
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

bool Server::Impl::reference_updated_since(
        const std::filesystem::path& path,
        std::optional<std::filesystem::file_time_type> before_time,
        std::uintmax_t before_size, Clock::time_point deadline) {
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

bool Server::Impl::wait_selected_plan(const std::string& plan_id, Clock::time_point deadline) {
    while (!stopping && !batch_stopping && Clock::now() < deadline) {
        try {
            const auto value = Json::parse(selection_json(),nullptr,false);
            if (value.value("actual_plan_id",std::string{}) == plan_id) return true;
        } catch (...) {}
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return false;
}

void Server::Impl::batch_fail(const std::string& reason) {
    std::lock_guard lock(mutex);
    batch.error = reason;
    batch.running = false;
}

void Server::Impl::batch_loop() noexcept {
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

std::pair<int,std::string> Server::Impl::start_batch(Clock::time_point deadline) {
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

std::string Server::Impl::batch_status_json() {
    std::lock_guard lock(mutex);
    return Json{{"running",batch.running},{"total",batch.total},{"done",batch.done},
        {"current_plan",batch.current_plan},{"error",batch.error}}.dump();
}

std::string Server::Impl::context_json() {
    update_context();
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(current.valid_until - Clock::now()).count();
    const bool valid = current.valid && remaining > 0;
    auto result = Json{{"valid",valid},{"map",valid ? current.map_name : std::string{}},
        {"team",valid && current.local_team != weapon::Team::UNKNOWN ? weapon::team_name(current.local_team) : ""},
        {"epoch",std::to_string(current.context_epoch)},
        {"remaining_ms",valid ? std::min<std::int64_t>(remaining,10000) : 0},
        {"auto_switch_generation",auto_switch_generation.load(std::memory_order_relaxed)},
        {"cycle_station_generation",cycle_station_generation.load(std::memory_order_relaxed)}};
    { std::lock_guard lock(mutex); result["generation"]=selection_context; }
    if (radar) {
        try {
            const auto extra = Json::parse(radar->context_json(Clock::now()),nullptr,false);
            if (extra.is_object()) {
                result["radar_self_color"]=extra.at("self_color");
                result["radar_color_generation"]=extra.at("self_color_generation");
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

std::string Server::Impl::capture_context_json(Clock::time_point request_deadline, bool standing) {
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

} // namespace grenade_web
