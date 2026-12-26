#include "aim/aim_impl_internal.h"

namespace aim::detail {

bool finite_box(const Detection& detection) noexcept {
    return std::isfinite(detection.x1) && std::isfinite(detection.y1) &&
           std::isfinite(detection.x2) && std::isfinite(detection.y2) &&
           std::isfinite(detection.confidence) &&
           detection.x2 > detection.x1 && detection.y2 > detection.y1 &&
           detection.confidence >= 0.0f && detection.confidence <= 1.0f;
}

bool contains_class(const std::vector<int>& classes, int class_id) {
    return std::find(classes.begin(), classes.end(), class_id) != classes.end();
}

float box_iou(const Track& track, const Observation& observation) noexcept {
    const float left = std::max(track.x1, observation.x1);
    const float top = std::max(track.y1, observation.y1);
    const float right = std::min(track.x2, observation.x2);
    const float bottom = std::min(track.y2, observation.y2);
    const float intersection = std::max(0.0f, right - left) *
                               std::max(0.0f, bottom - top);
    const float track_area = (track.x2 - track.x1) * (track.y2 - track.y1);
    const float observation_area =
        (observation.x2 - observation.x1) *
        (observation.y2 - observation.y1);
    const float denominator = track_area + observation_area - intersection;
    return denominator > 0.0f ? intersection / denominator : 0.0f;
}

float center_distance(float x1, float y1, float x2, float y2) noexcept {
    return std::hypot(x1 - x2, y1 - y2);
}

float clamp_delta_seconds(double value) noexcept {
    return static_cast<float>(std::clamp(value, 1.0 / 1000.0, 0.05));
}

void clamp_vector(float& x, float& y, float maximum) noexcept {
    const float magnitude = std::hypot(x, y);
    if (magnitude <= maximum || magnitude <= 0.0f) return;
    const float scale = maximum / magnitude;
    x *= scale;
    y *= scale;
}

void clamp_tracking_vector_preserving_y(
        float& x, float& y, float maximum) noexcept {
    const double limit = std::max(0.0, static_cast<double>(maximum));
    const float float_limit = static_cast<float>(limit);
    y = std::clamp(y, -float_limit, float_limit);
    const double y_value = static_cast<double>(y);
    const double x_budget = std::sqrt(std::max(
        0.0, limit * limit - y_value * y_value));
    float x_limit = static_cast<float>(x_budget);
    // double 预算转回控制状态的 float 后可能向圆盘外舍入；此时只把
    // 实验轴 X 向零收一个 ULP，Y candidate 继续保持原值。
    if (x_limit > 0.0f &&
        std::hypot(static_cast<double>(x_limit), y_value) > limit) {
        x_limit = std::nextafter(x_limit, 0.0f);
    }
    x = std::clamp(x, -x_limit, x_limit);
}

void clamp_tracking_command_preserving_y(
        int& x, int& y, float maximum) noexcept {
    const double limit = std::max(0.0, static_cast<double>(maximum));
    const double integer_maximum =
        static_cast<double>(std::numeric_limits<int>::max());
    const auto floor_to_int = [&](double value) {
        return value >= integer_maximum
            ? std::numeric_limits<int>::max()
            : static_cast<int>(std::floor(value));
    };
    const int y_limit = floor_to_int(limit);
    y = std::clamp(y, -y_limit, y_limit);
    const double y_value = static_cast<double>(y);
    const double x_budget = std::sqrt(std::max(
        0.0, limit * limit - y_value * y_value));
    int x_limit = floor_to_int(x_budget);
    // sqrt 紧邻整数格点时可能向上舍入；最终以整数欧氏合同再校正一次，
    // 只收缩实验轴 X，不触碰已经冻结的 Y。
    if (x_limit > 0 &&
        std::hypot(static_cast<double>(x_limit), y_value) > limit) {
        --x_limit;
    }
    x = std::clamp(x, -x_limit, x_limit);
}

void clamp_tracking_vector(float& x, float& y, float maximum) noexcept {
    const double limit = std::max(0.0, static_cast<double>(maximum));
    const double magnitude = std::hypot(static_cast<double>(x), static_cast<double>(y));
    if (magnitude <= limit || magnitude == 0.0) return;
    const double scale = limit / magnitude;
    x = static_cast<float>(x * scale);
    y = static_cast<float>(y * scale);
    // 同比收缩保留输入方向，不先耗尽某一轴；向零修正浮点圆盘边界。
    if (std::hypot(static_cast<double>(x), static_cast<double>(y)) > limit) {
        x = std::nextafter(x, 0.0f);
        y = std::nextafter(y, 0.0f);
    }
}

void clamp_tracking_command(int& x, int& y, float maximum) noexcept {
    const double limit = std::max(0.0, static_cast<double>(maximum));
    const double magnitude = std::hypot(static_cast<double>(x), static_cast<double>(y));
    if (magnitude <= limit || magnitude == 0.0) return;
    const double target_x = x * (limit / magnitude);
    const double target_y = y * (limit / magnitude);
    x = static_cast<int>(std::lround(target_x));
    y = static_cast<int>(std::lround(target_y));
    // 最近整数可能落在圆盘外；每次选择距同比目标更近的内收格点，
    // 等距时确定性内收X，不采用整段Y优先分配；余数只保存未裁切请求。
    while (std::hypot(static_cast<double>(x), static_cast<double>(y)) > limit) {
        const int next_x = x == 0 ? 0 : x + (x > 0 ? -1 : 1);
        const int next_y = y == 0 ? 0 : y + (y > 0 ? -1 : 1);
        const double cost_x = std::hypot(next_x - target_x, y - target_y);
        const double cost_y = std::hypot(x - target_x, next_y - target_y);
        if (x != 0 && (y == 0 || cost_x <= cost_y)) x = next_x;
        else y = next_y;
    }
}

void move_vector_toward(float target_x, float target_y,
                        float maximum_delta,
                        float& current_x, float& current_y) noexcept {
    const float delta_x = target_x - current_x;
    const float delta_y = target_y - current_y;
    const float distance = std::hypot(delta_x, delta_y);
    if (distance <= maximum_delta || distance <= 0.0f) {
        current_x = target_x;
        current_y = target_y;
        return;
    }
    const float scale = maximum_delta / distance;
    current_x += delta_x * scale;
    current_y += delta_y * scale;
}

float common_edge_motion(float first_residual,
                         float second_residual) noexcept {
    if (first_residual * second_residual <= 0.0f) return 0.0f;
    return std::copysign(
        std::min(std::abs(first_residual), std::abs(second_residual)),
        first_residual);
}

void clear_horizontal_trend_change_point(Track& track) noexcept {
    track.horizontal_trend_change.side = 0.0f;
    track.horizontal_trend_change.count = 0;
}

void reset_horizontal_trend(Track& track) noexcept {
    track.horizontal_trend.next = 0;
    track.horizontal_trend.count = 0;
    track.horizontal_trend_rebuilding_from_partial = false;
    clear_horizontal_trend_change_point(track);
}

void append_horizontal_trend(
        Track& track, std::chrono::steady_clock::time_point captured_at,
        float center_x_ratio) noexcept {
    HorizontalTrendHistory& history = track.horizontal_trend;
    history.captured_at[history.next] = captured_at;
    history.center_x_ratio[history.next] = center_x_ratio;
    history.next = (history.next + 1) % kTrackHorizontalTrendSampleCount;
    history.count = std::min(
        history.count + 1, kTrackHorizontalTrendSampleCount);
}

bool latest_horizontal_trend_center_x_ratio(
        const Track& track, float& center_x_ratio) noexcept {
    const HorizontalTrendHistory& history = track.horizontal_trend;
    if (history.count == 0) return false;
    const std::size_t newest =
        (history.next + kTrackHorizontalTrendSampleCount - 1) %
        kTrackHorizontalTrendSampleCount;
    center_x_ratio = history.center_x_ratio[newest];
    return true;
}

HorizontalTrendEstimate estimate_horizontal_trend(
        const Track& track,
        std::chrono::steady_clock::time_point estimated_at) noexcept {
    const HorizontalTrendHistory& history = track.horizontal_trend;
    if (history.count < kTrackHorizontalTrendMinimumSampleCount) return {};

    const std::size_t oldest =
        (history.next + kTrackHorizontalTrendSampleCount - history.count) %
        kTrackHorizontalTrendSampleCount;
    const std::size_t newest =
        (history.next + kTrackHorizontalTrendSampleCount - 1) %
        kTrackHorizontalTrendSampleCount;
    const auto reference_time = history.captured_at[newest];
    double mean_time = 0.0;
    double mean_position = 0.0;
    for (std::size_t offset = 0; offset < history.count; ++offset) {
        const std::size_t index =
            (oldest + offset) % kTrackHorizontalTrendSampleCount;
        mean_time += std::chrono::duration<double>(
            history.captured_at[index] - reference_time).count();
        mean_position += history.center_x_ratio[index];
    }
    mean_time /= static_cast<double>(history.count);
    mean_position /= static_cast<double>(history.count);

    double covariance = 0.0;
    double time_variance = 0.0;
    for (std::size_t offset = 0; offset < history.count; ++offset) {
        const std::size_t index =
            (oldest + offset) % kTrackHorizontalTrendSampleCount;
        const double time = std::chrono::duration<double>(
            history.captured_at[index] - reference_time).count();
        const double centered_time = time - mean_time;
        covariance += centered_time *
            (static_cast<double>(history.center_x_ratio[index]) - mean_position);
        time_variance += centered_time * centered_time;
    }
    if (time_variance <= std::numeric_limits<double>::epsilon()) return {};

    const double velocity = covariance / time_variance;
    const double latest_position = mean_position - velocity * mean_time;
    const double projection_seconds = std::chrono::duration<double>(
        estimated_at - reference_time).count();
    const double position = latest_position + velocity * projection_seconds;
    if (!std::isfinite(position) || !std::isfinite(velocity)) return {};
    return {true, static_cast<float>(position), static_cast<float>(velocity)};
}

void reset_horizontal_geometry_history(Track& track) noexcept {
    track.horizontal_direction.next = 0;
    track.horizontal_direction.count = 0;
    track.horizontal_direction.travelled_distance_x = 0.0;
    track.horizontal_direction.travelled_distance_y = 0.0;
    track.horizontal_direction.motion_x = {};
}

void reset_horizontal_direction_history(Track& track) noexcept {
    reset_horizontal_geometry_history(track);
    track.horizontal_direction.motion_y = {};
}

void update_axis_motion_evidence(
        AxisMotionEvidence& evidence, float position_ratio,
        std::chrono::steady_clock::time_point captured_at) noexcept {
    if (!evidence.initialized || captured_at <= evidence.last_at) {
        evidence.last_at = captured_at;
        evidence.last_position_ratio = position_ratio;
        evidence.consistent_elapsed_seconds = 0.0f;
        evidence.consistent_displacement_ratio = 0.0f;
        evidence.zero_gap_elapsed_seconds = 0.0f;
        evidence.direction = 0.0f;
        evidence.initialized = true;
        return;
    }
    const float elapsed_seconds = static_cast<float>(
        std::chrono::duration<double>(captured_at - evidence.last_at).count());
    const float displacement = position_ratio - evidence.last_position_ratio;
    const float displacement_epsilon = std::numeric_limits<float>::epsilon();
    if (std::fabs(displacement) > displacement_epsilon) {
        evidence.zero_gap_elapsed_seconds = 0.0f;
        const float direction = std::copysign(1.0f, displacement);
        if (direction != evidence.direction) {
            evidence.consistent_elapsed_seconds = elapsed_seconds;
            evidence.consistent_displacement_ratio = displacement;
            evidence.direction = direction;
        } else {
            evidence.consistent_elapsed_seconds += elapsed_seconds;
            evidence.consistent_displacement_ratio += displacement;
        }
    } else {
        evidence.zero_gap_elapsed_seconds = std::min(
            evidence.zero_gap_elapsed_seconds + elapsed_seconds,
            kPredictionStaticReleaseConfirmSeconds);
        if (evidence.zero_gap_elapsed_seconds >= kPredictionStaticReleaseConfirmSeconds) {
            evidence.consistent_elapsed_seconds = 0.0f;
            evidence.consistent_displacement_ratio = 0.0f;
            evidence.direction = 0.0f;
        }
    }
    evidence.last_at = captured_at;
    evidence.last_position_ratio = position_ratio;
}

void append_horizontal_direction_history(
        Track& track, std::chrono::steady_clock::time_point captured_at,
        float center_x_ratio, float center_y_ratio,
        float motion_center_y_ratio) noexcept {
    HorizontalDirectionHistory& history = track.horizontal_direction;
    if (history.count != 0) {
        const std::size_t newest =
            (history.next + kTrackHorizontalTrendSampleCount - 1) %
            kTrackHorizontalTrendSampleCount;
        if (history.count == kTrackHorizontalTrendSampleCount) {
            const std::size_t second_oldest =
                (history.next + 1) % kTrackHorizontalTrendSampleCount;
            history.travelled_distance_x -= std::fabs(
                static_cast<double>(history.center_x_ratio[second_oldest]) -
                static_cast<double>(history.center_x_ratio[history.next]));
            history.travelled_distance_y -= std::fabs(
                static_cast<double>(history.center_y_ratio[second_oldest]) -
                static_cast<double>(history.center_y_ratio[history.next]));
        }
        history.travelled_distance_x += std::fabs(
            static_cast<double>(center_x_ratio) -
            static_cast<double>(history.center_x_ratio[newest]));
        history.travelled_distance_y += std::fabs(
            static_cast<double>(center_y_ratio) -
            static_cast<double>(history.center_y_ratio[newest]));
    }
    history.center_x_ratio[history.next] = center_x_ratio;
    history.center_y_ratio[history.next] = center_y_ratio;
    history.next = (history.next + 1) % kTrackHorizontalTrendSampleCount;
    history.count = std::min(history.count + 1, kTrackHorizontalTrendSampleCount);
    update_axis_motion_evidence(history.motion_x, center_x_ratio, captured_at);
    update_axis_motion_evidence(history.motion_y, motion_center_y_ratio, captured_at);
}

bool axis_motion_is_consistent_for(
        const Track& track, bool vertical,
        float minimum_seconds, float minimum_displacement_ratio) noexcept {
    const AxisMotionEvidence& evidence = vertical
        ? track.horizontal_direction.motion_y
        : track.horizontal_direction.motion_x;
    const float velocity = vertical ? track.vy : track.vx;
    return evidence.initialized &&
        evidence.consistent_elapsed_seconds > 0.0f &&
        evidence.consistent_elapsed_seconds >= minimum_seconds &&
        std::fabs(evidence.consistent_displacement_ratio) >= minimum_displacement_ratio &&
        evidence.direction * velocity > 0.0f;
}

float horizontal_direction_efficiency(const Track& track) noexcept {
    const HorizontalDirectionHistory& history = track.horizontal_direction;
    if (history.count < kTrackHorizontalTrendMinimumSampleCount) return 1.0f;
    const std::size_t oldest =
        (history.next + kTrackHorizontalTrendSampleCount - history.count) %
        kTrackHorizontalTrendSampleCount;
    const std::size_t newest =
        (history.next + kTrackHorizontalTrendSampleCount - 1) %
        kTrackHorizontalTrendSampleCount;
    const double travelled_distance = std::max(0.0, history.travelled_distance_x);
    if (travelled_distance <= std::numeric_limits<double>::epsilon()) return 0.0f;
    const double net_distance = std::fabs(
        static_cast<double>(history.center_x_ratio[newest]) -
        static_cast<double>(history.center_x_ratio[oldest]));
    return static_cast<float>(std::clamp(net_distance / travelled_distance, 0.0, 1.0));
}

float horizontal_direction_path_share(const Track& track) noexcept {
    const HorizontalDirectionHistory& history = track.horizontal_direction;
    const double travelled_x = std::max(0.0, history.travelled_distance_x);
    const double travelled_y = std::max(0.0, history.travelled_distance_y);
    const double travelled = travelled_x + travelled_y;
    if (travelled <= std::numeric_limits<double>::epsilon()) return 1.0f;
    return static_cast<float>(std::clamp(travelled_x / travelled, 0.0, 1.0));
}

void append_horizontal_trend_change_candidate(
        Track& track, float side,
        std::chrono::steady_clock::time_point captured_at,
        float center_x_ratio) noexcept {
    HorizontalTrendChangePoint& change = track.horizontal_trend_change;
    if (side != change.side) {
        clear_horizontal_trend_change_point(track);
        change.side = side;
    }
    if (change.count >= kTrackHorizontalTrendChangePointConfirmSampleCount) return;
    change.captured_at[change.count] = captured_at;
    change.center_x_ratio[change.count] = center_x_ratio;
    ++change.count;
}

void commit_horizontal_trend_change_point(Track& track) noexcept {
    const HorizontalTrendChangePoint change = track.horizontal_trend_change;
    reset_horizontal_trend(track);
    for (std::size_t index = 0; index < change.count; ++index) {
        append_horizontal_trend(
            track, change.captured_at[index], change.center_x_ratio[index]);
    }
}

void reset_horizontal_raw_motion(Track& track) noexcept {
    track.horizontal_raw_motion.next = 0;
    track.horizontal_raw_motion.count = 0;
}

void append_horizontal_raw_motion(Track& track, float velocity_x) noexcept {
    HorizontalRawMotionHistory& history = track.horizontal_raw_motion;
    history.velocity_x[history.next] = velocity_x;
    history.next = (history.next + 1) % kTrackHorizontalRawMotionSampleCount;
    history.count = std::min(history.count + 1, kTrackHorizontalRawMotionSampleCount);
}

float median_horizontal_raw_velocity_x(const Track& track) noexcept {
    const HorizontalRawMotionHistory& history = track.horizontal_raw_motion;
    if (history.count < kTrackHorizontalRawMotionSampleCount) return track.vx;
    const float first = history.velocity_x[0];
    const float second = history.velocity_x[1];
    const float third = history.velocity_x[2];
    return first + second + third -
        std::min({first, second, third}) - std::max({first, second, third});
}

bool latest_two_horizontal_raw_motion_same_direction(
    const Track& track, float direction) noexcept {
    const HorizontalRawMotionHistory& history = track.horizontal_raw_motion;
    if (history.count < 2 || direction == 0.0f) return false;
    const std::size_t latest =
        (history.next + kTrackHorizontalRawMotionSampleCount - 1) %
        kTrackHorizontalRawMotionSampleCount;
    const std::size_t previous =
        (history.next + kTrackHorizontalRawMotionSampleCount - 2) %
        kTrackHorizontalRawMotionSampleCount;
    return history.velocity_x[latest] * direction > 0.0f &&
        history.velocity_x[previous] * direction > 0.0f;
}

float horizontal_prediction_unsupported_weight(
    const Track& track, float predicted_velocity_x) noexcept {
    const HorizontalRawMotionHistory& history = track.horizontal_raw_motion;
    if (history.count < kTrackHorizontalRawMotionSampleCount ||
        predicted_velocity_x == 0.0f) {
        return 0.0f;
    }
    float maximum_motion_ratio = 0.0f;
    for (const float observed_velocity_x : history.velocity_x) {
        maximum_motion_ratio = std::max(
            maximum_motion_ratio,
            std::fabs(observed_velocity_x / predicted_velocity_x));
    }
    return 1.0f - std::clamp(
        maximum_motion_ratio / kTrackHorizontalRecentMotionMaximumPredictionRatio,
        0.0f, 1.0f);
}

float normalized_position(float value, float minimum, float maximum) noexcept {
    const float size = maximum - minimum;
    if (size <= 0.0f) return 0.5f;
    return std::clamp((value - minimum) / size, 0.0f, 1.0f);
}

std::pair<float, float> point_from_ratio(
        float x1, float y1, float x2, float y2,
        float ratio_x, float ratio_y) noexcept {
    return {
        x1 + (x2 - x1) * std::clamp(ratio_x, 0.0f, 1.0f),
        y1 + (y2 - y1) * std::clamp(ratio_y, 0.0f, 1.0f)};
}

float current_horizontal_aim_x(const Track& track) noexcept {
    if (track.current_body_anchor) return track.current_body_anchor->x;
    return track.x1 + (track.x2 - track.x1) * std::clamp(track.aim_ratio_x, 0.0f, 1.0f);
}

std::vector<int> minimum_cost_assignment(const std::vector<std::vector<float>>& costs) {
    if (costs.empty()) return {};
    const std::size_t row_count = costs.size();
    const std::size_t column_count = costs.front().size();
    if (column_count == 0) return std::vector<int>(row_count, -1);

    const std::size_t size = row_count + column_count;
    std::vector<std::vector<double>> square(size + 1, std::vector<double>(size + 1, 0.0));
    for (std::size_t row = 0; row < size; ++row) {
        for (std::size_t column = 0; column < size; ++column) {
            if (row < row_count && column < column_count) {
                square[row + 1][column + 1] = costs[row][column];
            } else if (row < row_count) {
                square[row + 1][column + 1] = kUnmatchedAssignmentCost;
            }
        }
    }

    std::vector<double> row_potential(size + 1, 0.0);
    std::vector<double> column_potential(size + 1, 0.0);
    std::vector<std::size_t> matched_row(size + 1, 0);
    std::vector<std::size_t> previous_column(size + 1, 0);
    std::vector<double> minimum(size + 1);
    for (std::size_t row = 1; row <= size; ++row) {
        matched_row[0] = row;
        std::size_t column = 0;
        std::fill(minimum.begin(), minimum.end(), std::numeric_limits<double>::max());
        std::vector<bool> used(size + 1, false);
        do {
            used[column] = true;
            const std::size_t current_row = matched_row[column];
            double delta = std::numeric_limits<double>::max();
            std::size_t next_column = 0;
            for (std::size_t candidate = 1; candidate <= size; ++candidate) {
                if (used[candidate]) continue;
                const double reduced = square[current_row][candidate] -
                    row_potential[current_row] - column_potential[candidate];
                if (reduced < minimum[candidate]) {
                    minimum[candidate] = reduced;
                    previous_column[candidate] = column;
                }
                if (minimum[candidate] < delta) {
                    delta = minimum[candidate];
                    next_column = candidate;
                }
            }
            for (std::size_t candidate = 0; candidate <= size; ++candidate) {
                if (used[candidate]) {
                    row_potential[matched_row[candidate]] += delta;
                    column_potential[candidate] -= delta;
                } else {
                    minimum[candidate] -= delta;
                }
            }
            column = next_column;
        } while (matched_row[column] != 0);

        do {
            const std::size_t next_column = previous_column[column];
            matched_row[column] = matched_row[next_column];
            column = next_column;
        } while (column != 0);
    }

    std::vector<int> assignment(row_count, -1);
    for (std::size_t column = 1; column <= size; ++column) {
        const std::size_t row = matched_row[column];
        if (row == 0 || row > row_count || column > column_count) continue;
        if (costs[row - 1][column - 1] < kUnmatchedAssignmentCost) {
            assignment[row - 1] = static_cast<int>(column - 1);
        }
    }
    return assignment;
}

void imm_kalman_init(AxisImmKalman& kf, float pos, float vel) noexcept {
    kf.pos = {pos, pos};
    kf.vel = {vel, vel};
    kf.p_pp = {16.0f, 16.0f};
    kf.p_pv = {0.0f, 0.0f};
    kf.p_vv = {400.0f, 1200.0f};
    kf.prob = {0.75f, 0.25f};
    kf.innovation_var = 16.0f;
    kf.initialized = true;
}

std::pair<float, float> imm_kalman_predict(
        AxisImmKalman& kf, float dt, float q_cv, float q_maneuver) noexcept {
    if (!kf.initialized) return {0.0f, 0.0f};
    dt = std::clamp(dt, 0.0005f, 0.1f);
    // 2x2 马尔可夫切换矩阵：稳态高保持 (0.96)，机动态快速回落 (0.88)
    constexpr float p00 = 0.96f;
    constexpr float p01 = 0.04f;
    constexpr float p10 = 0.12f;
    constexpr float p11 = 0.88f;

    const float c0 = p00 * kf.prob[0] + p10 * kf.prob[1];
    const float c1 = p01 * kf.prob[0] + p11 * kf.prob[1];
    const float safe_c0 = std::max(c0, 1e-6f);
    const float safe_c1 = std::max(c1, 1e-6f);

    const std::array<float, 2> mu0{
        (p00 * kf.prob[0]) / safe_c0, (p10 * kf.prob[1]) / safe_c0};
    const std::array<float, 2> mu1{
        (p01 * kf.prob[0]) / safe_c1, (p11 * kf.prob[1]) / safe_c1};

    std::array<float, 2> mix_pos{};
    std::array<float, 2> mix_vel{};
    std::array<float, 2> mix_pp{};
    std::array<float, 2> mix_pv{};
    std::array<float, 2> mix_vv{};

    for (int j = 0; j < 2; ++j) {
        const auto& w = (j == 0) ? mu0 : mu1;
        mix_pos[j] = w[0] * kf.pos[0] + w[1] * kf.pos[1];
        mix_vel[j] = w[0] * kf.vel[0] + w[1] * kf.vel[1];
        for (int i = 0; i < 2; ++i) {
            const float dp = kf.pos[i] - mix_pos[j];
            const float dv = kf.vel[i] - mix_vel[j];
            mix_pp[j] += w[i] * (kf.p_pp[i] + dp * dp);
            mix_pv[j] += w[i] * (kf.p_pv[i] + dp * dv);
            mix_vv[j] += w[i] * (kf.p_vv[i] + dv * dv);
        }
    }

    kf.prob[0] = safe_c0;
    kf.prob[1] = safe_c1;
    const float norm_c = kf.prob[0] + kf.prob[1];
    if (norm_c > 0.0f) {
        kf.prob[0] /= norm_c;
        kf.prob[1] /= norm_c;
    }

    const float dt2 = dt * dt;
    const float dt3 = dt2 * dt * 0.5f;
    const float dt4 = dt2 * dt2 * 0.25f;
    const std::array<float, 2> q{q_cv, q_maneuver};
    for (int j = 0; j < 2; ++j) {
        kf.pos[j] = mix_pos[j] + mix_vel[j] * dt;
        kf.vel[j] = mix_vel[j];
        const float pp = mix_pp[j] + 2.0f * dt * mix_pv[j] + dt2 * mix_vv[j] + dt4 * q[j];
        const float pv = mix_pv[j] + dt * mix_vv[j] + dt3 * q[j];
        const float vv = mix_vv[j] + dt2 * q[j];
        kf.p_pp[j] = std::clamp(pp, 1e-4f, 1e6f);
        kf.p_pv[j] = std::clamp(pv, -1e6f, 1e6f);
        kf.p_vv[j] = std::clamp(vv, 1e-4f, 1e7f);
    }

    const float comb_pos = kf.prob[0] * kf.pos[0] + kf.prob[1] * kf.pos[1];
    const float comb_vel = kf.prob[0] * kf.vel[0] + kf.prob[1] * kf.vel[1];
    kf.innovation_var = std::max(
        1.0f, kf.prob[0] * kf.p_pp[0] + kf.prob[1] * kf.p_pp[1]);
    return {comb_pos, comb_vel};
}

std::pair<float, float> imm_kalman_update(
        AxisImmKalman& kf, float z, float r_var) noexcept {
    if (!kf.initialized) {
        imm_kalman_init(kf, z, 0.0f);
        return {z, 0.0f};
    }
    r_var = std::max(0.25f, r_var);
    std::array<float, 2> likelihood{1e-6f, 1e-6f};
    constexpr float kInvSqrt2Pi = 0.39894228f;
    for (int j = 0; j < 2; ++j) {
        const float y = z - kf.pos[j];
        const float s = std::max(0.25f, kf.p_pp[j] + r_var);
        const float exponent = -0.5f * (y * y) / s;
        likelihood[j] = std::max(
            1e-9f, (kInvSqrt2Pi / std::sqrt(s)) * std::exp(std::max(-30.0f, exponent)));
        const float k0 = kf.p_pp[j] / s;
        const float k1 = kf.p_pv[j] / s;
        kf.pos[j] += k0 * y;
        kf.vel[j] += k1 * y;
        const float new_pp = (1.0f - k0) * kf.p_pp[j];
        const float new_pv = (1.0f - k0) * kf.p_pv[j];
        const float new_vv = kf.p_vv[j] - k1 * kf.p_pv[j];
        kf.p_pp[j] = std::clamp(new_pp, 1e-4f, 1e6f);
        kf.p_pv[j] = std::clamp(new_pv, -1e6f, 1e6f);
        kf.p_vv[j] = std::clamp(new_vv, 1e-4f, 1e7f);
    }

    const float p0 = kf.prob[0] * likelihood[0];
    const float p1 = kf.prob[1] * likelihood[1];
    const float sum = p0 + p1;
    if (sum > 0.0f) {
        kf.prob[0] = std::clamp(p0 / sum, 0.02f, 0.98f);
        kf.prob[1] = 1.0f - kf.prob[0];
    }
    const float comb_pos = kf.prob[0] * kf.pos[0] + kf.prob[1] * kf.pos[1];
    const float comb_vel = kf.prob[0] * kf.vel[0] + kf.prob[1] * kf.vel[1];
    kf.innovation_var = std::max(
        1.0f, kf.prob[0] * kf.p_pp[0] + kf.prob[1] * kf.p_pp[1]);
    return {comb_pos, comb_vel};
}

float imm_kalman_mahalanobis_sq(
        const AxisImmKalman& kf, float z, float r_var) noexcept {
    if (!kf.initialized) return 0.0f;
    const float comb_pos = kf.prob[0] * kf.pos[0] + kf.prob[1] * kf.pos[1];
    const float y = z - comb_pos;
    const float s = std::max(1.0f, kf.innovation_var + std::max(0.25f, r_var));
    return (y * y) / s;
}

} // namespace aim::detail
