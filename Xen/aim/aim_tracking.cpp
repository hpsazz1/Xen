#include "aim/aim_impl_internal.h"

using namespace aim::detail;

std::vector<Observation> Aim::Impl::build_observations(const AimFrame& frame) const {
    std::vector<const Detection*> bodies;
    std::vector<const Detection*> heads;
    for (const auto& detection : frame.detections) {
        if (!finite_box(detection) || detection.confidence < config.low_confidence) continue;
        if (contains_class(config.head_class_ids, detection.class_id)) {
            heads.push_back(&detection);
        } else if (config.person_class_ids.empty() ||
                   contains_class(config.person_class_ids, detection.class_id)) {
            bodies.push_back(&detection);
        }
    }

    if (bodies.size() > 1) {
        // 滤除同一目标在 NMS(0.45) 下残留的嵌套上半身子框（面积 < 全身框 75%、IoSmaller >= 80%、同宽且顶边对齐），
        // 防止低面积残影半身框在 head_costs 归一化距离中抢走唯一头框，导致主追踪全身框在头/胸之间上下跳变。
        std::sort(bodies.begin(), bodies.end(), [](const Detection* a, const Detection* b) {
            const float area_a = (a->x2 - a->x1) * (a->y2 - a->y1);
            const float area_b = (b->x2 - b->x1) * (b->y2 - b->y1);
            return a->confidence * std::sqrt(std::max(1.0f, area_a)) >
                b->confidence * std::sqrt(std::max(1.0f, area_b));
        });
        std::vector<const Detection*> filtered_bodies;
        filtered_bodies.reserve(bodies.size());
        for (const Detection* cand : bodies) {
            const float cw = cand->x2 - cand->x1;
            const float ch = cand->y2 - cand->y1;
            const float carea = cw * ch;
            bool nested_duplicate = false;
            for (const Detection* kept : filtered_bodies) {
                const float kw = kept->x2 - kept->x1;
                const float kh = kept->y2 - kept->y1;
                const float karea = kw * kh;
                if (carea >= karea * 0.75f) continue;
                const float ix1 = std::max(cand->x1, kept->x1);
                const float iy1 = std::max(cand->y1, kept->y1);
                const float ix2 = std::min(cand->x2, kept->x2);
                const float iy2 = std::min(cand->y2, kept->y2);
                if (ix2 <= ix1 || iy2 <= iy1) continue;
                const float inter = (ix2 - ix1) * (iy2 - iy1);
                const float io_smaller = inter / std::max(1.0f, carea);
                const float width_ratio = std::min(cw, kw) / std::max(1.0f, std::max(cw, kw));
                const bool top_aligned = std::fabs(cand->y1 - kept->y1) <= 0.20f * kh;
                if (io_smaller >= 0.80f && width_ratio >= 0.72f && top_aligned &&
                    kept->confidence >= cand->confidence * 0.75f) {
                    nested_duplicate = true;
                    break;
                }
            }
            if (!nested_duplicate) filtered_bodies.push_back(cand);
        }
        bodies.swap(filtered_bodies);
    }

    const auto detection_order = [](const Detection* left, const Detection* right) {
        const float left_x = (left->x1 + left->x2) * 0.5f;
        const float right_x = (right->x1 + right->x2) * 0.5f;
        if (left_x != right_x) return left_x < right_x;
        const float left_y = (left->y1 + left->y2) * 0.5f;
        const float right_y = (right->y1 + right->y2) * 0.5f;
        if (left_y != right_y) return left_y < right_y;
        return left->confidence > right->confidence;
    };
    std::sort(bodies.begin(), bodies.end(), detection_order);
    std::sort(heads.begin(), heads.end(), detection_order);

    std::vector<std::vector<float>> head_costs(
        bodies.size(), std::vector<float>(heads.size(), kInvalidAssignmentCost));
    for (std::size_t body_index = 0; body_index < bodies.size(); ++body_index) {
        const Detection& body = *bodies[body_index];
        const float body_width = body.x2 - body.x1;
        const float body_height = body.y2 - body.y1;
        const float body_area = body_width * body_height;
        const float expected_x = (body.x1 + body.x2) * 0.5f;
        const float expected_y = body.y1 + body_height * 0.20f;
        for (std::size_t head_index = 0; head_index < heads.size(); ++head_index) {
            const Detection& head = *heads[head_index];
            const float head_x = (head.x1 + head.x2) * 0.5f;
            const float head_y = (head.y1 + head.y2) * 0.5f;
            const float head_area = (head.x2 - head.x1) * (head.y2 - head.y1);
            const float area_ratio = body_area > 0.0f ? head_area / body_area : 1.0f;
            if (head_x < body.x1 || head_x > body.x2 ||
                head_y < body.y1 || head_y > body.y1 + body_height * 0.65f ||
                area_ratio < 0.01f || area_ratio > 0.40f) {
                continue;
            }
            head_costs[body_index][head_index] = center_distance(head_x, head_y, expected_x, expected_y) /
                std::max(1.0f, std::hypot(body_width, body_height));
        }
    }
    const std::vector<int> head_assignment = minimum_cost_assignment(head_costs);

    const float effective_body_aim_ratio = frame.is_sniper
        ? std::clamp(config.body_aim_height_ratio, 0.32f, 0.36f)
        : config.body_aim_height_ratio;
    std::vector<Observation> observations;
    observations.reserve(bodies.size() + heads.size());
    std::vector<bool> head_used(heads.size(), false);
    for (std::size_t body_index = 0; body_index < bodies.size(); ++body_index) {
        const Detection* body = bodies[body_index];
        Observation observation;
        observation.x1 = body->x1;
        observation.y1 = body->y1;
        observation.x2 = body->x2;
        observation.y2 = body->y2;
        observation.confidence = body->confidence;
        observation.aim_ratio_x = 0.5f;
        observation.aim_ratio_y = effective_body_aim_ratio;
        if (body_index < head_assignment.size() && head_assignment[body_index] >= 0) {
            const std::size_t head_index = static_cast<std::size_t>(head_assignment[body_index]);
            const Detection& head = *heads[head_index];
            head_used[head_index] = true;
            observation.aim_ratio_x = 0.5f;
            observation.aim_ratio_y = effective_body_aim_ratio;
            observation.confidence = std::max(observation.confidence, head.confidence);
            observation.aim_from_head = true;
            if (frame.preferred_part == AimFrame::PreferredPart::HEAD) {
                const float body_width = body->x2 - body->x1;
                const float body_height = body->y2 - body->y1;
                const float head_x = (head.x1 + head.x2) * 0.5f;
                const float head_box_ratio_y = frame.is_pistol
                    ? (frame.is_fast_pistol ? 0.68f : 0.62f)
                    : 0.56f;
                const float head_y = head.y1 + (head.y2 - head.y1) * head_box_ratio_y;
                observation.aim_ratio_x = std::clamp(
                    (head_x - body->x1) / std::max(1.0f, body_width), 0.0f, 1.0f);
                observation.aim_ratio_y = std::clamp(
                    (head_y - body->y1) / std::max(1.0f, body_height), 0.0f, 1.0f);
                observation.head_aim = true;
            } else {
                const float body_height = body->y2 - body->y1;
                const float head_bottom_ratio = std::clamp(
                    (head.y2 - body->y1) / std::max(1.0f, body_height), 0.0f, 1.0f);
                constexpr float kBodyBelowHeadMargin = 0.015f;
                const float max_below_head_ratio = frame.is_sniper ? 0.36f : 0.29f;
                const float min_body_ratio = std::min(
                    max_below_head_ratio, head_bottom_ratio + kBodyBelowHeadMargin);
                if (observation.aim_ratio_y < min_body_ratio) {
                    observation.aim_ratio_y = min_body_ratio;
                }
            }
        }
        const auto [aim_x, aim_y] = point_from_ratio(
            observation.x1, observation.y1, observation.x2, observation.y2,
            observation.aim_ratio_x, observation.aim_ratio_y);
        observation.aim_x = aim_x;
        observation.aim_y = aim_y;
        observations.push_back(observation);
    }

    for (std::size_t index = 0; index < heads.size(); ++index) {
        if (head_used[index]) continue;
        const Detection& head = *heads[index];
        Observation observation;
        observation.x1 = head.x1;
        observation.y1 = head.y1;
        observation.x2 = head.x2;
        observation.y2 = head.y2;
        observation.aim_ratio_x = 0.5f;
        observation.aim_ratio_y = frame.is_pistol
            ? (frame.is_fast_pistol ? 0.64f : 0.60f)
            : 0.54f;
        if (frame.preferred_part == AimFrame::PreferredPart::HEAD) {
            observation.head_aim = true;
        }
        observation.aim_x = head.x1 + (head.x2 - head.x1) * observation.aim_ratio_x;
        observation.aim_y = head.y1 + (head.y2 - head.y1) * observation.aim_ratio_y;
        observation.confidence = head.confidence;
        observation.head_only = true;
        observation.aim_from_head = true;
        observations.push_back(observation);
    }
    return observations;
}

void Aim::Impl::predict_tracks(std::chrono::steady_clock::time_point now, float diagonal) noexcept {
    for (auto& track : tracks) {
        track.current_body_anchor.reset();
        track.matched_observation_valid = false;
        track.matched_observation_x1 = 0.0f;
        track.matched_observation_y1 = 0.0f;
        track.matched_observation_x2 = 0.0f;
        track.matched_observation_y2 = 0.0f;
        track.matched_observation_head_only = false;
        track.matched_observation_aim_from_head = false;
        const float dt = clamp_delta_seconds(
            std::chrono::duration<double>(now - track.state_at).count());
        const float track_diag = std::max(
            1.0f, std::hypot(track.x2 - track.x1, track.y2 - track.y1));
        const float q_cv = std::max(4.0f, track_diag * 0.5f);
        const float q_maneuver = std::max(64.0f, track_diag * 12.0f);
        if (track.imm_x.initialized && track.imm_y.initialized) {
            (void)imm_kalman_predict(track.imm_x, dt, q_cv, q_maneuver);
            (void)imm_kalman_predict(track.imm_y, dt, q_cv, q_maneuver);
        }
        float dx = track.vx * dt;
        float dy = track.vy * dt;
        clamp_vector(dx, dy, diagonal * 0.25f);
        track.x1 += dx;
        track.x2 += dx;
        track.y1 += dy;
        track.y2 += dy;
        track.horizontal_reference_x += dx;
        track.aim_y += dy;
        track.predicted_motion_x = dx;
        track.prediction_dt = dt;
        track.state_at = now;
        track.predicted = true;
    }
}

void Aim::Impl::associate_stage(const std::vector<Observation>& observations,
                                bool high_stage, bool tentative_stage,
                                float diagonal, float roi_width,
                                std::vector<bool>& track_matched,
                                std::vector<bool>& observation_matched,
                                const AimFrame& frame) {
    std::vector<std::size_t> track_indices;
    std::vector<std::size_t> observation_indices;
    for (std::size_t ti = 0; ti < tracks.size(); ++ti) {
        if (tracks[ti].collapsed) continue;
        const bool tentative = tracks[ti].state == TrackState::TENTATIVE;
        if (!track_matched[ti] && tentative == tentative_stage) track_indices.push_back(ti);
    }
    for (std::size_t oi = 0; oi < observations.size(); ++oi) {
        const bool high = observations[oi].confidence >= config.high_confidence;
        if (!observation_matched[oi] && high == high_stage) observation_indices.push_back(oi);
    }
    if (track_indices.empty() || observation_indices.empty()) return;

    std::vector<std::vector<float>> costs(
        track_indices.size(), std::vector<float>(observation_indices.size(), kInvalidAssignmentCost));
    for (std::size_t row = 0; row < track_indices.size(); ++row) {
        const Track& track = tracks[track_indices[row]];
        const float track_x = (track.x1 + track.x2) * 0.5f;
        const float track_y = (track.y1 + track.y2) * 0.5f;
        const float track_width = track.x2 - track.x1;
        const float track_height = track.y2 - track.y1;
        for (std::size_t column = 0; column < observation_indices.size(); ++column) {
            const Observation& observation = observations[observation_indices[column]];
            const float observation_x = (observation.x1 + observation.x2) * 0.5f;
            const float observation_y = (observation.y1 + observation.y2) * 0.5f;
            const float normalized_distance = center_distance(track_x, track_y, observation_x, observation_y) /
                std::max(1.0f, diagonal);
            const float iou = box_iou(track, observation);
            const float r_var = std::max(2.0f, (1.1f - observation.confidence) * 16.0f);
            const float mahal_sq = (track.imm_x.initialized && track.imm_y.initialized)
                ? (imm_kalman_mahalanobis_sq(track.imm_x, observation_x, r_var) +
                   imm_kalman_mahalanobis_sq(track.imm_y, observation_y, r_var))
                : 0.0f;
            const bool mahal_ok = track.imm_x.initialized && track.imm_y.initialized &&
                mahal_sq <= kImmMahalanobisGateChi2;
            const bool top_clipped_recoil = frame.recoil_y_owned &&
                !observation.head_only && !track.head_only && observation.y1 <= 4.0f;
            const float x_inter = std::max(0.0f, std::min(track.x2, observation.x2) - std::max(track.x1, observation.x1));
            const float x_union = std::max(1.0f, std::max(track.x2, observation.x2) - std::min(track.x1, observation.x1));
            const float x_overlap = x_inter / x_union;
            const float horiz_dist = std::fabs(track_x - observation_x) / std::max(1.0f, roi_width);
            const bool top_clipped_ok = top_clipped_recoil && x_overlap >= 0.30f && horiz_dist <= config.max_center_distance;
            if (iou < config.min_iou && normalized_distance > config.max_center_distance && !mahal_ok && !top_clipped_ok) continue;

            float shape_cost = 0.0f;
            if (track.head_only == observation.head_only) {
                const float observation_width = observation.x2 - observation.x1;
                const float observation_height = observation.y2 - observation.y1;
                const float width_ratio = std::max(track_width, observation_width) /
                    std::max(1.0f, std::min(track_width, observation_width));
                const float height_ratio = top_clipped_recoil
                    ? 1.0f
                    : std::max(track_height, observation_height) /
                        std::max(1.0f, std::min(track_height, observation_height));
                shape_cost = std::clamp(
                    (std::log(width_ratio) + std::log(height_ratio)) / (2.0f * std::log(4.0f)),
                    0.0f, 1.0f);
            }
            float association_cost = (1.0f - iou) * 0.50f +
                normalized_distance * 0.35f + shape_cost * 0.15f;
            if (track.id == selected_track_id && track.state == TrackState::CONFIRMED) {
                association_cost = std::max(0.0f, association_cost - kSelectedTrackAssociationBias);
            }
            costs[row][column] = association_cost;
        }
    }

    const std::vector<int> assignment = minimum_cost_assignment(costs);
    for (std::size_t row = 0; row < assignment.size(); ++row) {
        if (assignment[row] < 0) continue;
        const std::size_t track_index = track_indices[row];
        const std::size_t observation_index = observation_indices[static_cast<std::size_t>(assignment[row])];
        if (track_matched[track_index] || observation_matched[observation_index]) continue;
        update_matched_track(tracks[track_index], observations[observation_index], diagonal, roi_width, frame);
        track_matched[track_index] = true;
        observation_matched[observation_index] = true;
    }
}

void Aim::Impl::update_tracks(const std::vector<Observation>& observations, const AimFrame& frame) {
    const float diagonal = std::hypot(
        static_cast<float>(frame.roi_width), static_cast<float>(frame.roi_height));
    const float roi_width = std::max(1.0f, static_cast<float>(frame.roi_width));
    collapsed_zones.erase(
        std::remove_if(collapsed_zones.begin(), collapsed_zones.end(),
            [&](const CollapsedZone& zone) { return frame.captured_at >= zone.expires_at; }),
        collapsed_zones.end());
    predict_tracks(frame.captured_at, diagonal);
    std::vector<bool> track_matched(tracks.size(), false);
    std::vector<bool> observation_matched(observations.size(), false);
    associate_stage(observations, true, false, diagonal, roi_width, track_matched, observation_matched, frame);
    associate_stage(observations, true, true, diagonal, roi_width, track_matched, observation_matched, frame);
    associate_stage(observations, false, false, diagonal, roi_width, track_matched, observation_matched, frame);
    associate_stage(observations, false, true, diagonal, roi_width, track_matched, observation_matched, frame);

    for (std::size_t index = 0; index < tracks.size(); ++index) {
        if (track_matched[index]) {
            tracks[index].last_observation_sequence = frame.sequence;
            tracks[index].last_observation_epoch = frame.observation_epoch;
            continue;
        }
        Track& track = tracks[index];
        track.raw_observation_pair_valid = false;
        track.shape_deformation_x_frames = 0;
        track.shape_deformation_y_frames = 0;
        track.horizontal_center_trend_frames = 0;
        track.partial_visibility_x_frames = 0;
        track.partial_visibility_x_side = 0.0f;
        track.pose_deformation_y_frames = 0;
        track.partial_visibility_x_recovery_pending = false;
        track.accepted_partial_visibility_x_width = 0.0f;
        track.accepted_partial_visibility_x_side = 0.0f;
        track.partial_visibility_x_reference_width = 0.0f;
        track.horizontal_velocity_isolation_frames = 0;
        track.horizontal_trend_observation_isolation_frames = 0;
        track.horizontal_maneuver_frames = 0;
        track.horizontal_maneuver_direction = 0.0f;
        track.horizontal_translation_evidence_x = 0.0f;
        track.horizontal_control_translation_evidence_x = 0.0f;
        track.horizontal_raw_left_motion_x = 0.0f;
        track.horizontal_raw_right_motion_x = 0.0f;
        track.horizontal_prediction_unsupported_seconds = 0.0f;
        track.horizontal_observation_initialized = false;
        track.last_observation_at = {};
        reset_horizontal_raw_motion(track);
        reset_horizontal_trend(track);
        reset_horizontal_direction_history(track);
        ++track.lost_frames;
        if (track.state == TrackState::CONFIRMED || track.state == TrackState::LOST) {
            track.state = TrackState::LOST;
            track.confidence *= 0.85f;
        }
    }

    for (std::size_t index = 0; index < observations.size(); ++index) {
        const float init_conf = observations[index].head_only
            ? std::max(config.low_confidence, config.high_confidence - 0.10f)
            : config.high_confidence;
        if (observation_matched[index] || observations[index].confidence < init_conf) continue;
        const Observation& observation = observations[index];
        tracks.push_back({
            next_track_id_advance(),
            config.min_confirmed_hits <= 1 ? TrackState::CONFIRMED : TrackState::TENTATIVE,
            observation.x1, observation.y1, observation.x2, observation.y2,
            observation.aim_x, observation.aim_y,
            observation.aim_ratio_x, observation.aim_ratio_y,
            0.0f, 0.0f, observation.confidence,
            1, 0, false, observation.head_only,
            observation.aim_from_head, observation.head_aim,
            1.0f / 240.0f, frame.captured_at});
        Track& created_track = tracks.back();
        imm_kalman_init(created_track.imm_x, (observation.x1 + observation.x2) * 0.5f, 0.0f);
        imm_kalman_init(created_track.imm_y, (observation.y1 + observation.y2) * 0.5f, 0.0f);
        created_track.filtered_width = observation.x2 - observation.x1;
        created_track.filtered_height = observation.y2 - observation.y1;
        created_track.last_observation_y1 = observation.y1;
        if (!observation.head_only) {
            created_track.reference_body_height = created_track.filtered_height;
            created_track.reference_y1 = observation.y1;
            created_track.reference_body_y2 = observation.y2;
            created_track.reference_body_aspect =
                created_track.filtered_width / std::max(1.0f, created_track.filtered_height);
        }
        // 刚倒地位置 1000ms 内冒出的扁平/低置信度/矮化或下沉跪倒尸体残影或坠地死人头不重新锁定（正常满身高站立活人零延迟放行）。
        if (!collapsed_zones.empty()) {
            const float cx = (observation.x1 + observation.x2) * 0.5f;
            const float cy = (observation.y1 + observation.y2) * 0.5f;
            const float obs_w = observation.x2 - observation.x1;
            const float obs_h = std::max(1.0f, observation.y2 - observation.y1);
            const float aspect_ratio = obs_w / obs_h;
            const bool flat_or_weak =
                (!observation.head_only && (aspect_ratio >= 0.62f || observation.confidence < 0.65f)) ||
                (observation.head_only && observation.confidence < 0.85f);
            for (const auto& zone : collapsed_zones) {
                if (cx >= zone.x1 && cx <= zone.x2 && cy >= zone.y1 && cy <= zone.y2) {
                    const bool shorter_or_lower_corpse = !observation.head_only &&
                        zone.reference_body_height >= 18.0f &&
                        (obs_h < 0.84f * zone.reference_body_height ||
                         observation.y1 > zone.reference_y1 + 0.16f * zone.reference_body_height);
                    const bool low_isolated_head = observation.head_only &&
                        zone.reference_body_height >= 18.0f &&
                        cy > zone.reference_y1 + 0.45f * zone.reference_body_height;
                    if (flat_or_weak || shorter_or_lower_corpse || low_isolated_head) {
                        created_track.collapsed = true;
                        break;
                    }
                }
            }
        }
        if (!observation.head_only) {
            append_horizontal_trend(
                created_track, frame.captured_at,
                (observation.x1 + observation.x2) * 0.5f / roi_width);
            append_horizontal_direction_history(
                created_track, frame.captured_at,
                (observation.x1 + observation.x2) * 0.5f / roi_width,
                (observation.y1 + observation.y2) * 0.5f / std::max(1.0f, static_cast<float>(frame.roi_height)),
                (observation.y1 + observation.y2) * 0.5f / std::max(1.0f, static_cast<float>(frame.roi_height)));
        }
        created_track.last_observation_x1 = observation.x1;
        created_track.last_observation_x2 = observation.x2;
        created_track.last_observation_aim_x = observation.aim_x;
        created_track.last_observation_at = frame.captured_at;
        created_track.last_observation_sequence = frame.sequence;
        created_track.last_observation_epoch = frame.observation_epoch;
        created_track.horizontal_observation_initialized = true;
        created_track.last_observation_head_only = observation.head_only;
        created_track.matched_observation_valid = true;
        created_track.matched_observation_x1 = observation.x1;
        created_track.matched_observation_y1 = observation.y1;
        created_track.matched_observation_x2 = observation.x2;
        created_track.matched_observation_y2 = observation.y2;
        created_track.matched_observation_head_only = observation.head_only;
        created_track.matched_observation_aim_from_head = observation.aim_from_head;
    }

    tracks.erase(std::remove_if(tracks.begin(), tracks.end(),
        [&](const Track& track) {
            if (track.collapsed) return true;
            const bool dying_shrink = track.collapse_steps >= 3 &&
                track.reference_body_height >= 18.0f &&
                (track.y2 - track.y1) <= track.reference_body_height * 0.82f;
            const int max_lost = dying_shrink
                ? std::min(config.max_lost_frames, 2)
                : (frame.recoil_y_owned ? std::max(config.max_lost_frames, 20) : config.max_lost_frames);
            const int tentative_limit = track.head_only ? 2 : 1;
            const int limit = track.state == TrackState::TENTATIVE ? tentative_limit : max_lost;
            return track.lost_frames > limit;
        }), tracks.end());
}

std::uint64_t Aim::Impl::next_track_id_advance() noexcept {
    const std::uint64_t value = next_track_id++;
    if (next_track_id == 0) next_track_id = 1;
    return value;
}

Track* Aim::Impl::select_target(const AimFrame& frame) noexcept {
    if (switch_cooldown > 0) --switch_cooldown;
    const float center_x = frame.control_center_x;
    const float center_y = frame.control_center_y;
    const float effective_acquisition_percent = frame.is_sniper
        ? std::max(config.acquisition_range_percent, 145.0f)
        : config.acquisition_range_percent;
    acquisition_range_radius = std::max(
        1.0f, std::min(frame.roi_width, frame.roi_height) * 0.5f * effective_acquisition_percent / 100.0f);
    active_range_radius = acquisition_range_radius;
    range_locked = false;
    range_allows_control = false;
    const float diagonal = std::max(
        1.0f,
        std::hypot(
            frame.roi_width * frame.source_pixels_per_roi_pixel_x * 0.5f,
            frame.roi_height * frame.source_pixels_per_roi_pixel_y * 0.5f));
    auto score = [&](const Track& track) {
        float value = std::hypot(
            (current_horizontal_aim_x(track) - center_x) * frame.source_pixels_per_roi_pixel_x,
            (track.aim_y - center_y) * frame.source_pixels_per_roi_pixel_y) / diagonal;
        value += (1.0f - track.confidence) * 0.25f;
        if (track.predicted) value += 0.30f;
        if (track.id == selected_track_id) value -= kSelectedTrackIdentityBias;
        return value;
    };

    const auto range_distance = [&](const Track& track) {
        return std::hypot(current_horizontal_aim_x(track) - center_x, track.aim_y - center_y);
    };
    const auto within_active_range = [&](const Track& track) {
        if (!track.predicted && track.matched_observation_valid) {
            const float nearest_x = std::clamp(center_x,
                track.matched_observation_x1, track.matched_observation_x2);
            const float nearest_y = std::clamp(center_y,
                track.matched_observation_y1, track.matched_observation_y2);
            return std::hypot(nearest_x - center_x, nearest_y - center_y) <= active_range_radius;
        }
        return range_distance(track) <= active_range_radius;
    };

    Track* current = nullptr;
    for (auto& track : tracks) {
        if (track.id == selected_track_id && track.state != TrackState::TENTATIVE && !track.collapsed) {
            current = &track;
            break;
        }
    }
    if (current && frame.lock_active) {
        if (frame.is_sniper) {
            active_range_radius = acquisition_range_radius;
        } else {
            constexpr float kMinimumLockedRangeRatio = 0.35f;
            constexpr float kBoxMarginRatio = 0.50f;
            const float current_distance = range_distance(*current);
            const float box_radius = std::hypot(current->x2 - current->x1, current->y2 - current->y1) * 0.5f;
            const float minimum_radius = acquisition_range_radius * kMinimumLockedRangeRatio;
            active_range_radius = std::clamp(
                std::max(minimum_radius, current_distance + box_radius * kBoxMarginRatio),
                minimum_radius, acquisition_range_radius);
        }
        range_locked = true;
    }

    Track* best = nullptr;
    float current_score = current ? score(*current) : std::numeric_limits<float>::max();
    float best_score = std::numeric_limits<float>::max();
    for (auto& track : tracks) {
        if (track.state == TrackState::TENTATIVE || track.collapsed) continue;
        const float value = score(track);
        if (!track.predicted && within_active_range(track) && value < best_score) {
            best = &track;
            best_score = value;
        }
    }

    if (!current) {
        selected_track_id = best ? best->id : 0;
        leading_track_id = 0;
        leading_frames = 0;
        if (best) range_allows_control = within_active_range(*best);
        return best;
    }
    range_allows_control = within_active_range(*current);
    if (!best || best->id == current->id || switch_cooldown > 0 ||
        best_score >= current_score * (1.0f - config.switch_margin)) {
        leading_track_id = 0;
        leading_frames = 0;
        return current;
    }
    if (leading_track_id == best->id) ++leading_frames;
    else { leading_track_id = best->id; leading_frames = 1; }
    if (leading_frames >= config.switch_confirm_frames) {
        selected_track_id = best->id;
        leading_track_id = 0;
        leading_frames = 0;
        switch_cooldown = config.switch_cooldown_frames;
        range_allows_control = within_active_range(*best);
        return best;
    }
    return current;
}
