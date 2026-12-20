// SPDX-License-Identifier: GPL-2.0-or-later
#include "model.h"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <stdexcept>

namespace xen_obs {
namespace {
std::string text(const Json& object, const char* key) {
    const auto value = object.find(key);
    return value != object.end() && value->is_string() ? value->get<std::string>() : std::string{};
}
bool positive_stamp(const Json& object, const char* key) noexcept {
    try {
        const auto it = object.find(key);
        if (it == object.end() || !it->is_string()) return false;
        const auto value = it->get<std::string>();
        std::int64_t parsed = 0;
        const auto result = std::from_chars(value.data(), value.data() + value.size(), parsed);
        return !value.empty() && result.ec == std::errc{} && result.ptr == value.data() + value.size() && parsed > 0;
    } catch (...) { return false; }
}
}

bool auto_walk_settled(bool settled, bool new_target, bool has_distance, double distance) noexcept {
    if (new_target) settled = true;
    if (has_distance) {
        if (distance <= 5.0) settled = true;
        else if (distance > 8.0) settled = false;
    }
    return settled;
}

double auto_walk_max_distance() noexcept {
    return 200.0;
}

int auto_walk_pulse_ms(double distance) noexcept {
    return distance <= 20.0 ? 30 : 80;
}

int auto_walk_interval_ms() noexcept {
    return 120;
}

namespace {
constexpr double kRadPerDeg = 3.14159265358979323846 / 180.0;
constexpr double kDegPerRad = 180.0 / 3.14159265358979323846;

double wrap_signed_deg(double deg) noexcept {
    if (!std::isfinite(deg)) return 0.0;
    double v = std::fmod(deg + 180.0, 360.0);
    if (v < 0.0) v += 360.0;
    return v - 180.0;
}
} // namespace

std::uint8_t auto_walk_wasd_mask(double relative_angle_deg, std::uint8_t prev_mask) noexcept {
    static constexpr std::uint8_t kMasks[8] = {1, 3, 2, 6, 4, 12, 8, 9};
    static constexpr double kCenters[8] = {0.0, 45.0, 90.0, 135.0, 180.0, -135.0, -90.0, -45.0};
    const double rel = wrap_signed_deg(relative_angle_deg);
    if (prev_mask != 0) {
        for (int i = 0; i < 8; ++i) {
            if (kMasks[i] == prev_mask) {
                if (std::abs(wrap_signed_deg(rel - kCenters[i])) <= 28.5) return prev_mask;
                break;
            }
        }
    }
    int best = 0;
    double best_err = 360.0;
    for (int i = 0; i < 8; ++i) {
        const double err = std::abs(wrap_signed_deg(rel - kCenters[i]));
        if (err < best_err) { best_err = err; best = i; }
    }
    return kMasks[best];
}

std::uint8_t auto_walk_opposite_mask(std::uint8_t mask) noexcept {
    std::uint8_t opp = 0;
    if (mask & 1U) opp |= 4U;
    if (mask & 4U) opp |= 1U;
    if (mask & 2U) opp |= 8U;
    if (mask & 8U) opp |= 2U;
    return opp;
}

int auto_walk_micro_pulse_ms(double distance_u) noexcept {
    if (!std::isfinite(distance_u)) return 28;
    return std::clamp(static_cast<int>(std::lround((distance_u - 2.0) * 9.0 + 20.0)), 25, 85);
}

void AutoWalkController::reset_motion() noexcept {
    phase_ = AutoWalkPhase::IDLE;
    active_mask_ = 0;
    active_shift_ = false;
    glide_shift_engaged_ = false;
    phase_until_ms_ = 0;
    best_dist_ = 0.0;
    micro_attempts_ = 0;
    have_est_ = false;
    vx_ = 0.0;
    vy_ = 0.0;
}

void AutoWalkController::reset() noexcept {
    settled_ = true;
    prev_now_ms_ = 0;
    last_valid_ms_ = 0;
    last_progress_ms_ = 0;
    last_radar_seq_ = 0;
    reset_motion();
}

AutoWalkOutput AutoWalkController::step(const AutoWalkInput& in) noexcept {
    AutoWalkOutput out;
    if (in.new_target) {
        settled_ = true;
        reset_motion();
    }
    const double dt_s = (prev_now_ms_ > 0 && in.now_ms >= prev_now_ms_)
        ? std::clamp(static_cast<double>(in.now_ms - prev_now_ms_) / 1000.0, 0.0, 0.08)
        : 0.0;
    prev_now_ms_ = in.now_ms;

    // 任意门禁不满足（非前台、切走道具、出生点、手动按左/右键或方向键、对齐锁定）立即零延迟释放。
    if (!in.eligible || !std::isfinite(in.target_x) || !std::isfinite(in.target_y) ||
        !std::isfinite(in.max_range_u)) {
        reset_motion();
        out.settled = settled_;
        out.phase = phase_;
        return out;
    }

    // 确定性 CS2 持雷速度观测器（跑步 245 u/s，静步 127 u/s）。
    if (dt_s > 0.0 && std::isfinite(in.yaw_game_deg)) {
        const double rad = in.yaw_game_deg * kRadPerDeg;
        const double fx = std::cos(rad), fy = std::sin(rad);
        const double lx = -fy, ly = fx;
        double wx = 0.0, wy = 0.0;
        if (active_mask_ & 1U) { wx += fx; wy += fy; }
        if (active_mask_ & 4U) { wx -= fx; wy -= fy; }
        if (active_mask_ & 2U) { wx += lx; wy += ly; }
        if (active_mask_ & 8U) { wx -= lx; wy -= ly; }
        const double wn = std::hypot(wx, wy);
        const double speed = active_shift_ ? 127.0 : 245.0;
        const double tvx = (wn > 1e-6) ? (wx / wn) * speed : 0.0;
        const double tvy = (wn > 1e-6) ? (wy / wn) * speed : 0.0;
        const double tau = (wn > 1e-6) ? 0.125 : 0.145;
        const double alpha = 1.0 - std::exp(-dt_s / tau);
        vx_ += (tvx - vx_) * alpha;
        vy_ += (tvy - vy_) * alpha;
    }

    const bool radar_ok = in.radar_valid && std::isfinite(in.radar_x) && std::isfinite(in.radar_y) &&
        std::isfinite(in.yaw_game_deg) && std::isfinite(in.radar_age_ms) && in.radar_age_ms <= 600.0;
    if (radar_ok) {
        last_valid_ms_ = in.now_ms;
        if (!have_est_ || in.radar_seq == 0 || in.radar_seq != last_radar_seq_) {
            const double cap_ms = static_cast<double>(in.now_ms) - std::max(0.0, in.radar_age_ms);
            if (!have_est_) {
                est_x_ = in.radar_x;
                est_y_ = in.radar_y;
            } else {
                const double dt_cap = std::clamp((cap_ms - est_cap_ms_) / 1000.0, 0.0, 0.20);
                const double pred_cap_x = est_x_ + vx_ * dt_cap;
                const double pred_cap_y = est_y_ + vy_ * dt_cap;
                const double innov = std::hypot(in.radar_x - pred_cap_x, in.radar_y - pred_cap_y);
                if (innov <= 6.0) {
                    est_x_ = 0.65 * in.radar_x + 0.35 * pred_cap_x;
                    est_y_ = 0.65 * in.radar_y + 0.35 * pred_cap_y;
                } else {
                    est_x_ = in.radar_x;
                    est_y_ = in.radar_y;
                }
            }
            est_cap_ms_ = cap_ms;
            last_radar_seq_ = in.radar_seq;
            have_est_ = true;
        }
    } else {
        // 滑行中容忍短时单帧雷达检测瞬断（≤320ms），超时或非滑行态立即释放。
        if (phase_ != AutoWalkPhase::GLIDING || !have_est_ || (in.now_ms - last_valid_ms_) > 320) {
            reset_motion();
            out.settled = settled_;
            out.phase = phase_;
            return out;
        }
    }

    const double dt_pred = std::clamp((static_cast<double>(in.now_ms) - est_cap_ms_) / 1000.0, 0.0, 0.14);
    const double pred_x = est_x_ + vx_ * dt_pred;
    const double pred_y = est_y_ + vy_ * dt_pred;
    const double raw_dx = in.target_x - (radar_ok ? in.radar_x : est_x_);
    const double raw_dy = in.target_y - (radar_ok ? in.radar_y : est_y_);
    const double raw_dist = std::hypot(raw_dx, raw_dy);
    const double pred_dx = in.target_x - pred_x;
    const double pred_dy = in.target_y - pred_y;
    const double pred_dist = std::hypot(pred_dx, pred_dy);

    if (raw_dist > in.max_range_u) {
        reset_motion();
        out.settled = settled_;
        out.phase = phase_;
        return out;
    }

    if (phase_ == AutoWalkPhase::STUCK_COOLDOWN) {
        if (in.now_ms >= phase_until_ms_) {
            phase_ = AutoWalkPhase::IDLE;
            micro_attempts_ = 0;
        }
        active_mask_ = 0;
        active_shift_ = false;
        out.settled = settled_;
        out.phase = phase_;
        return out;
    }

    if (phase_ == AutoWalkPhase::BRAKING) {
        if (in.now_ms >= phase_until_ms_) {
            phase_ = AutoWalkPhase::SETTLING;
            phase_until_ms_ = in.now_ms + 105;
            active_mask_ = 0;
            active_shift_ = false;
        }
        out.wasd_mask = active_mask_;
        out.shift = active_shift_;
        out.fast_radar = true;
        out.settled = settled_;
        out.phase = phase_;
        return out;
    }

    if (phase_ == AutoWalkPhase::MICRO_TRIM) {
        if (in.now_ms >= phase_until_ms_) {
            phase_ = AutoWalkPhase::SETTLING;
            phase_until_ms_ = in.now_ms + 105;
            active_mask_ = 0;
            active_shift_ = false;
        }
        out.wasd_mask = active_mask_;
        out.shift = active_shift_;
        out.fast_radar = true;
        out.settled = settled_;
        out.phase = phase_;
        return out;
    }

    if (phase_ == AutoWalkPhase::SETTLING) {
        active_mask_ = 0;
        active_shift_ = false;
        if (in.now_ms < phase_until_ms_) {
            out.fast_radar = true;
            out.settled = settled_;
            out.phase = phase_;
            return out;
        }
        settled_ = auto_walk_settled(settled_, false, true, raw_dist);
        if (settled_) {
            reset_motion();
            out.settled = true;
            out.phase = AutoWalkPhase::IDLE;
            return out;
        }
        if (raw_dist <= 16.0) {
            if (micro_attempts_ >= 6) {
                phase_ = AutoWalkPhase::STUCK_COOLDOWN;
                phase_until_ms_ = in.now_ms + 900;
                out.settled = settled_;
                out.phase = phase_;
                return out;
            }
            const double rel = wrap_signed_deg(std::atan2(raw_dy, raw_dx) * kDegPerRad - in.yaw_game_deg);
            active_mask_ = auto_walk_wasd_mask(rel, 0);
            active_shift_ = true;
            phase_ = AutoWalkPhase::MICRO_TRIM;
            phase_until_ms_ = in.now_ms + auto_walk_micro_pulse_ms(raw_dist);
            ++micro_attempts_;
            out.wasd_mask = active_mask_;
            out.shift = active_shift_;
            out.fast_radar = true;
            out.settled = settled_;
            out.phase = phase_;
            return out;
        }
        // 距离仍 > 16u，重新进入丝滑连续滑行。
        phase_ = AutoWalkPhase::GLIDING;
        glide_shift_engaged_ = raw_dist <= 34.0;
        best_dist_ = pred_dist;
        last_progress_ms_ = in.now_ms;
        micro_attempts_ = 0;
    }

    if (phase_ == AutoWalkPhase::IDLE) {
        settled_ = auto_walk_settled(settled_, false, true, raw_dist);
        if (settled_ || raw_dist <= 5.0) {
            active_mask_ = 0;
            active_shift_ = false;
            out.settled = settled_;
            out.phase = AutoWalkPhase::IDLE;
            return out;
        }
        if (raw_dist <= 14.0) {
            const double rel = wrap_signed_deg(std::atan2(raw_dy, raw_dx) * kDegPerRad - in.yaw_game_deg);
            active_mask_ = auto_walk_wasd_mask(rel, 0);
            active_shift_ = true;
            phase_ = AutoWalkPhase::MICRO_TRIM;
            phase_until_ms_ = in.now_ms + auto_walk_micro_pulse_ms(raw_dist);
            micro_attempts_ = 1;
            out.wasd_mask = active_mask_;
            out.shift = active_shift_;
            out.fast_radar = true;
            out.settled = settled_;
            out.phase = phase_;
            return out;
        }
        phase_ = AutoWalkPhase::GLIDING;
        glide_shift_engaged_ = pred_dist <= 34.0;
        best_dist_ = pred_dist;
        last_progress_ms_ = in.now_ms;
        micro_attempts_ = 0;
    }

    // --- GLIDING：8 方向连续满速/静步滑行 + 预测性反向键急停刹车 ---
    if (pred_dist <= best_dist_ - 3.0) {
        best_dist_ = pred_dist;
        last_progress_ms_ = in.now_ms;
    } else if (in.now_ms - last_progress_ms_ >= 900) {
        active_mask_ = 0;
        active_shift_ = false;
        phase_ = AutoWalkPhase::STUCK_COOLDOWN;
        phase_until_ms_ = in.now_ms + 900;
        out.settled = settled_;
        out.phase = phase_;
        return out;
    }

    const double cur_speed = std::hypot(vx_, vy_);
    const double brake_dist = std::clamp(cur_speed * 0.058 + 1.5, 5.2, 16.0);
    if (pred_dist <= brake_dist) {
        const std::uint8_t opp = auto_walk_opposite_mask(active_mask_);
        const int brake_ms = (cur_speed > 170.0) ? 55 : ((cur_speed > 60.0) ? 35 : 0);
        if (opp != 0 && brake_ms > 0) {
            active_mask_ = opp;
            active_shift_ = false;
            phase_ = AutoWalkPhase::BRAKING;
            phase_until_ms_ = in.now_ms + brake_ms;
        } else {
            active_mask_ = 0;
            active_shift_ = false;
            phase_ = AutoWalkPhase::SETTLING;
            phase_until_ms_ = in.now_ms + 105;
        }
        out.wasd_mask = active_mask_;
        out.shift = active_shift_;
        out.fast_radar = true;
        out.settled = settled_;
        out.phase = phase_;
        return out;
    }

    if (pred_dist <= 34.0) glide_shift_engaged_ = true;
    const double rel = wrap_signed_deg(std::atan2(pred_dy, pred_dx) * kDegPerRad - in.yaw_game_deg);
    active_mask_ = auto_walk_wasd_mask(rel, active_mask_);
    active_shift_ = glide_shift_engaged_;
    out.wasd_mask = active_mask_;
    out.shift = active_shift_;
    out.fast_radar = true;
    out.settled = settled_;
    out.phase = AutoWalkPhase::GLIDING;
    return out;
}

std::string grenade_utility_label(std::string_view utility) {
    if (utility == "smoke") return "烟雾弹";
    if (utility == "flash") return "闪光弹";
    if (utility == "molotov") return "燃烧弹";
    if (utility == "he") return "高爆手雷";
    if (utility == "decoy") return "诱饵弹";
    return {};
}

double hud_position_excess(double distance, double match_distance) noexcept {
    if (!std::isfinite(distance) || !std::isfinite(match_distance)) return 0.0;
    return distance > match_distance ? distance - match_distance : 0.0;
}

bool waiting_for_spawn(const Json& context, const Json& position) {
    if (!context.is_object() || !position.is_object() ||
        !context.contains("valid") || context["valid"]!=true ||
        text(context,"round_phase")!="freezetime") return false;
    const auto team=text(context,"team"), map=text(context,"map");
    if ((team!="CT" && team!="T") || map.empty() || text(position,"map")!=map ||
        text(position,"team")!=team) return false;
    const auto hint=position.find("freeze_spawn");
    return hint!=position.end() && hint->is_object() && hint->contains("slot") &&
           (*hint)["slot"].is_number_integer() && (*hint)["slot"]==0;
}

std::string hud_spawn_status(const Json& hud) {
    if (!hud.value("spawn",false) || !hud.value("position_matched",false)) return {};
    const auto slot = text(hud,"confirmed_spawn");
    return slot.empty() ? std::string{} : "出生点已确认 " + slot;
}

HudVisibility resolve_hud_visibility(bool display_has_plan,
                                     bool grenade_card_allowed,
                                     bool guidance_active,
                                     bool holding_grenade,
                                     bool move_matched,
                                     bool move_active) noexcept {
    HudVisibility vis;
    if (move_matched && move_active) {
        vis.show_movement_hud = true;
        return vis;
    }
    if (display_has_plan) {
        vis.show_grenade_hud = true;
        vis.show_grenade_card = grenade_card_allowed || guidance_active;
        return vis;
    }
    if (move_matched && !holding_grenade) {
        vis.show_movement_hud = true;
        return vis;
    }
    return vis;
}

HumanTurnProfile human_turn_profile(double abs_deg, bool vertical) noexcept {
    const double deg = std::isfinite(abs_deg) ? std::max(0.0, abs_deg) : 0.0;
    HumanTurnProfile p;
    if (vertical) {
        // 实局 240fps 录像平静垂直标定：均速 22–35°/s、峰值 45–68°/s（25°≈1.0s、40°≈1.35s），快起缓落
        p.duration_s = std::clamp(0.24 + 0.058 * std::pow(deg, 0.80), 0.28, 1.55);
        p.gamma = 0.84;
    } else {
        // 实局 240fps 录像水平标定：中小幅均速 104°/s、全样本 184°/s，钟形比 ≈1.96
        p.duration_s = std::clamp(0.11 + 0.015 * std::pow(deg, 0.72), 0.12, 0.78);
        p.gamma = 0.88;
    }
    return p;
}

double human_turn_progress(double elapsed_s, const HumanTurnProfile& profile) noexcept {
    if (!std::isfinite(elapsed_s) || elapsed_s <= 0.0) return 0.0;
    const double dur = (std::isfinite(profile.duration_s) && profile.duration_s > 1e-4)
        ? profile.duration_s : 0.20;
    if (elapsed_s >= dur) return 1.0;
    const double u = std::clamp(elapsed_s / dur, 0.0, 1.0);
    const double gamma = (std::isfinite(profile.gamma) && profile.gamma > 0.2 && profile.gamma < 2.0)
        ? profile.gamma : 0.88;
    const double tau = std::pow(u, gamma);
    return std::clamp(tau * tau * tau * (10.0 + tau * (-15.0 + 6.0 * tau)), 0.0, 1.0);
}

Json sync_paint_packet(const std::string& marker_id, const std::string& source_session,
                       std::int64_t paint_begin, std::int64_t paint_end, std::int64_t paint_system) {
    if (marker_id.empty() || source_session.empty() || paint_begin <= 0 || paint_end < paint_begin || paint_system <= 0)
        throw std::invalid_argument("录像同步绘制时间无效");
    return {{"schema",1},{"stage","paint"},{"marker_id",marker_id},{"source_session",source_session},
        {"source_paint_begin_steady_ns",std::to_string(paint_begin)},
        {"source_paint_end_steady_ns",std::to_string(paint_end)},
        {"source_paint_system_unix_ns",std::to_string(paint_system)},{"duration_ms",2000}};
}

bool sync_reply_accepted(const Json& reply, const std::string& marker_id) noexcept {
    try {
        if (!reply.is_object() || text(reply,"state") != "queued" || text(reply,"marker_id") != marker_id ||
            !positive_stamp(reply,"aux_received_steady_ns") || !positive_stamp(reply,"aux_replied_steady_ns")) return false;
        return std::stoll(text(reply,"aux_replied_steady_ns")) >= std::stoll(text(reply,"aux_received_steady_ns"));
    } catch (...) { return false; }
}

Json sync_receipt_packet(const Json& paint, const Json& reply, std::int64_t received) {
    const auto marker_id = text(paint,"marker_id");
    if (!sync_reply_accepted(reply,marker_id) || !positive_stamp(paint,"source_send_steady_ns") ||
        received < std::stoll(text(paint,"source_send_steady_ns")))
        throw std::invalid_argument("录像同步回执时间无效");
    auto result = paint;
    result["stage"] = "receipt";
    result["source_reply_received_steady_ns"] = std::to_string(received);
    result["aux_received_steady_ns"] = reply.at("aux_received_steady_ns");
    result["aux_replied_steady_ns"] = reply.at("aux_replied_steady_ns");
    return result;
}

bool sync_show_expired(const SyncShowPermit& permit, std::int64_t now) noexcept {
    return permit.marker_id.empty() || permit.issued_steady_ns <= 0 || now < permit.issued_steady_ns ||
        now - permit.issued_steady_ns >= 2000000000LL;
}
bool sync_show_current(const SyncShowPermit& permit, const std::string& marker_id,
                       std::uint64_t configuration, std::int64_t now) noexcept {
    return permit.marker_id == marker_id && permit.configuration == configuration && !sync_show_expired(permit,now);
}
bool sync_status_available(const Json& reply) noexcept {
    try {
        const auto available=reply.find("available");
        return reply.is_object() && available!=reply.end() && available->is_boolean() && available->get<bool>();
    } catch (...) { return false; }
}

std::string percent_encode(std::string_view value, bool file_path) {
    constexpr char digits[] = "0123456789ABCDEF";
    std::string result;
    result.reserve(value.size() * 3);
    for (const unsigned char c : value) {
        const bool unreserved = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
        if (unreserved || (file_path && (c == '/' || c == ':'))) result.push_back(static_cast<char>(c));
        else { result.push_back('%'); result.push_back(digits[c >> 4]); result.push_back(digits[c & 15]); }
    }
    return result;
}

bool valid_plan_id(std::string_view value) {
    return !value.empty() && value.size() <= 200 && value.ends_with(".json") &&
        value.find_first_of("/\\\r\n") == std::string_view::npos && value.find("..") == std::string_view::npos;
}

std::string file_url(const std::filesystem::path& path) {
    // OBS默认模块目录是相对工作目录的路径；浏览器file URL必须含真实盘符。
    const auto utf8 = std::filesystem::canonical(path).generic_u8string();
    return "file:///" + percent_encode(std::string(utf8.begin(), utf8.end()), true);
}

void Model::reset() { seen_request_.clear(); display_request_.clear(); initialized_ = false; displayed_ = false; }

bool CaptureJobState::start(std::uint64_t now_ms) {
    if (running_) return false;
    started_ms_ = now_ms;
    running_ = true;
    return true;
}

std::optional<std::string> CaptureJobState::poll(std::uint64_t now_ms,
    std::optional<int> exit_code, const Json& status) {
    if (!running_) return std::nullopt;
    if (exit_code) {
        running_ = false;
        const auto state = text(status, "state");
        const auto message = text(status, "message");
        // pending保留采集工具给出的待发送说明，不把已保留的资源当作发送成功。
        if (state == "pending") return message.empty() ? "采集资源已保留，等待发送" : message;
        if (state == "failed") return message.empty() ? "采集失败，请查看日志" : message;
        if (*exit_code != 0)
            return "采集进程异常退出（退出码 " + std::to_string(*exit_code) + "），请查看日志";
        const auto terminal = status.find("terminal");
        if (state == "sent" && terminal != status.end() && terminal->is_boolean() && terminal->get<bool>())
            return message.empty() ? "采集完成，资源已发送" : message;
        return "采集进程已结束，但没有完成回执，请查看日志";
    }
    if (now_ms >= started_ms_ && now_ms - started_ms_ >= 30000) {
        running_ = false;
        return "采集超时（30秒），请查看日志";
    }
    return std::nullopt;
}

void MenuSelectionState::open(const Json& selection) {
    generation_ = text(selection, "generation");
    request_id_ = text(selection, "request_id");
    baseline_known_ = !generation_.empty();
    pending_after_open_ = false;
    opened_ = true;
}

bool MenuSelectionState::should_close(const Json& selection) {
    if (!opened_) return false;
    const auto generation = text(selection, "generation");
    const auto request_id = text(selection, "request_id");
    const auto state = text(selection, "state");
    // 无快照打开时，重连带来的旧selected只能建立基线；先看到的新pending仍可等待其完成。
    if (!baseline_known_) {
        if (!generation.empty()) {
            generation_ = generation;
            request_id_ = request_id;
            baseline_known_ = true;
            pending_after_open_ = state == "pending" && !request_id.empty();
        }
        return false;
    }
    if (state != "selected") return false;
    if (generation.empty() || request_id.empty() ||
        (generation == generation_ && request_id == request_id_ && !pending_after_open_)) return false;
    const auto plan = text(selection, "plan_id");
    const auto guidance = selection.find("guidance");
    return valid_plan_id(plan) && text(selection, "actual_plan_id") == plan &&
        guidance != selection.end() && guidance->is_object() && text(*guidance, "plan_id") == plan;
}

void MenuSelectionState::reset() {
    generation_.clear(); request_id_.clear();
    opened_ = false; baseline_known_ = false; pending_after_open_ = false;
}

void bind_reference_images(Json& card, const std::string& base_url) {
    const auto plan = text(card,"plan_id"), revision = text(card,"revision");
    if (!valid_plan_id(plan) || revision.empty()) return;
    const auto suffix = "?plan_id=" + percent_encode(plan) + "&revision=" + percent_encode(revision);
    if (card.value("aim_ready",false)) card["aim_url"] = base_url + "/reference/aim.png" + suffix;
    const auto map = text(card,"spawn_map"), team = text(card,"spawn_team");
    const bool has_standing = card.value("standing_ready",false);
    if (!map.empty() && (team == "T" || team == "CT")) {
        card["standing_ready"] = true;
        card["standing_url"] = base_url + "/spawn-image.jpg?map=" + percent_encode(map) + "&team=" + team;
        card.erase("standing_marker");
        // 旧共图上的编号可能不同。没有正式总图时只允许回退本方案独立截图。
        if (has_standing && !card.value("shared_spawn",true))
            card["standing_fallback_url"] = base_url + "/reference/standing.png" + suffix;
    } else if (has_standing) {
        card["standing_url"] = base_url + "/reference/standing.png" + suffix;
    }
}

View Model::update(const Json& selection, const Json& reference, const Json& catalog,
                   const std::string& base_url) {
    View result;
    const auto request_id = text(selection, "request_id");
    const auto requested = text(selection, "plan_id");
    const auto generation = text(selection, "generation");
    const auto request = !request_id.empty() && !generation.empty() && valid_plan_id(requested)
        ? generation + "\n" + request_id + "\n" + requested : std::string{};
    // 首次连接只记基线，不能把上次投掷留下的selected误认为新的人工选择。
    if (!initialized_) { initialized_ = true; seen_request_ = request; return result; }
    if (request != seen_request_) {
        seen_request_ = request;
        display_request_ = request;
        displayed_ = false;
    }
    if (request.empty() || display_request_ != request) return result;
    const auto selection_state = text(selection, "state");
    if (selection_state == "pending") return result;
    if (selection_state != "selected") { display_request_.clear(); return result; }
    const auto actual = text(selection, "actual_plan_id");
    const auto guide = selection.find("guidance");
    if (!valid_plan_id(actual) || actual != requested || guide == selection.end() || !guide->is_object() ||
        text(*guide, "plan_id") != actual) {
        // Session回执与App快照可能相差一次发布；只允许未显示的新请求等待身份一致。
        if (displayed_) display_request_.clear();
        return result;
    }
    const auto revision = text(reference, "revision");
    const bool bound = reference.is_object() &&
        text(reference, "plan_id") == actual && !revision.empty();
    const bool aim_ready = bound && reference.value("aim_ready", reference.value("ready", false));
    const bool standing_ready = bound && reference.value("standing_ready", reference.value("ready", false));
    const auto state = text(*guide, "state");
    if (state != "selected" && state != "aligning" && state != "failed") {
        display_request_.clear(); return result;
    }
    // 对齐、取消后已清除display_request，后续selected、PgDn换图和重新找点均不能复活它。

    std::string title = actual.substr(0, actual.size() - 5);
    std::string tactics, recommended;
    if (catalog.is_array()) for (const auto& entry : catalog) {
        if (entry.is_object() && text(entry, "id") == actual) {
            const auto zh = text(entry, "name_zh");
            if (!zh.empty()) title = zh;
            else if (!text(entry, "name").empty()) title = text(entry, "name");
            if (!text(entry, "tactics").empty()) tactics = text(entry, "tactics");
            recommended = text(entry, "recommended_throw_time");
            break;
        }
    }
    if (bound) {
        if (!text(reference, "tactics").empty()) tactics = text(reference, "tactics");
        if (!text(reference, "name_zh").empty()) title = text(reference, "name_zh");
        else if (!text(reference, "name").empty()) title = text(reference, "name");
        if (!text(reference, "recommended_throw_time").empty())
            recommended = text(reference, "recommended_throw_time");
    }
    result.visible = true;
    displayed_ = true;
    result.payload = bound ? reference : Json::object();
    result.payload["title"] = title;
    result.payload["state"] = state;
    result.payload["message"] = text(*guide, "message");
    result.payload["ready"] = aim_ready;
    result.payload["aim_ready"] = aim_ready;
    result.payload["standing_ready"] = standing_ready;
    if (!tactics.empty()) result.payload["tactics"] = tactics;
    if (!recommended.empty()) result.payload["recommended_throw_time"] = recommended;
    if (bound) bind_reference_images(result.payload,base_url);
    if (!aim_ready && !result.payload.value("standing_ready",false)) {
        result.payload["reason"] = "PgUp采站位图；试投成功并复位后PgDn采瞄点图，两者互相独立。";
    }
    return result;
}
}
