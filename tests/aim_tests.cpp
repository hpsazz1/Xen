#include "aim/aim.h"
#include "aim/aim_prediction_internal.h"
#include "log/log.h"

#include "aim_fixed_scene_replay_fixture.h"
#include "aim_superjump_current_random_move_replay_fixture.h"
#include "aim_superjump_quantization_lag_replay_fixture.h"
#include "aim_latest_physical_replay_fixture.h"
#include "aim_latest_static_replay_fixture.h"
#include "aim_superjump_actual_game_replay_fixture.h"
#include "aim_superjump_latest_random_move_replay_fixture.h"
#include "aim_superjump_landmark_replay_fixture.h"
#include "aim_superjump_random_move_replay_fixture.h"
#include "aim_static_closed_loop_replay_fixture.h"
#include "aim_x_plant_holdout_fixture.h"
#include "aim_x_latest_automatic_holdout_fixture.h"
#include "aim_x_latest_pixel_holdout_fixture.h"
#include "aim_x_plant_replay_fixture.h"
#include "aim_x_two_dof_holdout_fixture.h"
#include "aim_x_current_observation_fixture.h"
#include "aim_x_deadzone_state_replay_fixture.h"
#include "aim_x_current_response_replay_fixture.h"
#include "aim_x_opposed_edge_replay_fixture.h"
#include "aim_x_position_tail_replay_fixture.h"
#include "aim_x_edge_continuity_replay_fixture.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <iostream>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

int run_aim_feedback_budget_tests();
int run_aim_width_observation_tests();

namespace {

int failures = 0;

void expect(bool condition, const std::string& message) {
    if (condition) return;
    ++failures;
    std::cerr << "[失败] " << message << '\n';
}

void expect_current_horizontal_base(const AimResult& result,
                                    const std::string& context) {
    if (!result.has_target) return;
    const float track_center_x =
        (result.target.x1 + result.target.x2) * 0.5f;
    expect(std::fabs(result.target.base_aim_x - track_center_x) <= 0.001f,
           context + "：base X 必须等于当前 Track 归一化锚点，base/Track=" +
               std::to_string(result.target.base_aim_x) + "/" +
               std::to_string(track_center_x));
}

// 从公开 Track、原始可见框和夹具已知的完整身体位置构造合同。
// 不读取 partial 标记、内部参考宽或历史拟合值来决定是否应当通过。
float visible_body_reference(const AimResult& result,
                             const Detection& observation,
                             float full_body_reference_x,
                             float range_percent) {
    const float inset = (1.0f - range_percent / 100.0f) * 0.5f;
    const float track_width = result.target.x2 - result.target.x1;
    const float visible_width = observation.x2 - observation.x1;
    const float track_min = result.target.x1 + track_width * inset;
    const float track_max = result.target.x2 - track_width * inset;
    const float visible_min = observation.x1 + visible_width * inset;
    const float visible_max = observation.x2 - visible_width * inset;
    const float common_min = std::max(track_min, visible_min);
    const float common_max = std::min(track_max, visible_max);
    // 两安全窗不相交时当前可见窗优先，不能以旧 Track 窗把点推入遮挡。
    return common_min <= common_max
        ? std::clamp(full_body_reference_x, common_min, common_max)
        : std::clamp(full_body_reference_x, visible_min, visible_max);
}

void expect_visible_body_reference(const AimResult& result,
                                   const Detection& observation,
                                   float full_body_reference_x,
                                   float range_percent,
                                   float tolerance,
                                   const std::string& context) {
    if (!result.has_target) return;
    const float expected_x = visible_body_reference(
        result, observation, full_body_reference_x, range_percent);
    const float inset = (1.0f - range_percent / 100.0f) * 0.5f;
    const float width = observation.x2 - observation.x1;
    expect(result.target.base_aim_x >= observation.x1 + width * inset - 0.001f &&
               result.target.base_aim_x <= observation.x2 - width * inset + 0.001f,
           context + "：参考点必须位于本帧原始可见身体安全窗");
    expect(std::fabs(result.target.base_aim_x - expected_x) <= tolerance,
           context + "：部分遮挡身体点须为完整输入参考在当前安全窗的投影，"
               "base/expected=" + std::to_string(result.target.base_aim_x) +
               "/" + std::to_string(expected_x));
}

bool contains_log_text(const std::vector<std::string>& lines,
                       const std::string& text) {
    return std::any_of(
        lines.begin(), lines.end(), [&text](const std::string& line) {
            return line.find(text) != std::string::npos;
        });
}

std::size_t count_log_text(const std::vector<std::string>& lines,
                           const std::string& text) {
    return static_cast<std::size_t>(std::count_if(
        lines.begin(), lines.end(), [&text](const std::string& line) {
            return line.find(text) != std::string::npos;
        }));
}

Detection body(float center_x, float center_y,
               float confidence = 0.9f) {
    return {center_x - 20.0f, center_y - 40.0f,
            center_x + 20.0f, center_y + 40.0f,
            confidence, 0};
}

Detection body_box(float center_x, float center_y,
                   float width, float height,
                   float confidence = 0.9f) {
    return {center_x - width * 0.5f, center_y - height * 0.5f,
            center_x + width * 0.5f, center_y + height * 0.5f,
            confidence, 0};
}

Detection head(float center_x, float center_y, float confidence = 0.95f) {
    return {center_x - 7.0f,
            center_y - 7.0f,
            center_x + 7.0f,
            center_y + 7.0f,
            confidence,
            1};
}

Detection head_box(float center_x,
                   float center_y,
                   float width,
                   float height,
                   float confidence = 0.95f) {
    return {center_x - width * 0.5f,
            center_y - height * 0.5f,
            center_x + width * 0.5f,
            center_y + height * 0.5f,
            confidence,
            1};
}

AimFrame make_frame(std::uint64_t sequence,
                    std::chrono::steady_clock::time_point time) {
    AimFrame frame;
    frame.sequence = sequence;
    frame.captured_at = time;
    frame.roi_width = 320;
    frame.roi_height = 320;
    frame.control_center_x = 160.0f;
    frame.control_center_y = 160.0f;
    return frame;
}


// 仅夹具相机真值提供背景观测；不从人物或控制器内部估计反推。
struct FixtureBackground {
    float previous_camera_x = 0.0f;
    std::uint64_t previous_sequence = 0;
    std::chrono::steady_clock::time_point previous_at{};
    void observe(AimFrame& frame, float camera_x) {
        frame.observation_epoch = 1;
        if (previous_sequence != 0) {
            auto& motion = frame.background_motion_x;
            motion.status = AimBackgroundMotionStatus::VALID;
            motion.sequence = frame.sequence;
            motion.previous_sequence = previous_sequence;
            motion.captured_at = frame.captured_at;
            motion.previous_captured_at = previous_at;
            motion.observation_epoch = frame.observation_epoch;
            motion.dx_roi_pixels = -(camera_x - previous_camera_x);
            motion.usable_patch_count = 2;
            motion.min_response = 1.0f;
        }
        previous_camera_x = camera_x;
        previous_sequence = frame.sequence;
        previous_at = frame.captured_at;
    }
};

// 固定相机合成测试专用：命令仅作为输出检查，不推动输入几何。
// 仅构造真实连续帧对，时间/身份断裂时首帧没有背景观测。
class FixedCameraPredictionAim : public Aim {
public:
    using Aim::Aim;
    AimResult process(AimFrame frame) {
        if (frame.observation_epoch == 0) frame.observation_epoch = 1;
        if (previous_sequence_ != 0 && frame.sequence > previous_sequence_ &&
            frame.captured_at > previous_at_ &&
            frame.observation_epoch == previous_epoch_) {
            auto& bg = frame.background_motion_x;
            bg.status = AimBackgroundMotionStatus::VALID;
            bg.sequence = frame.sequence;
            bg.previous_sequence = previous_sequence_;
            bg.captured_at = frame.captured_at;
            bg.previous_captured_at = previous_at_;
            bg.observation_epoch = frame.observation_epoch;
            bg.dx_roi_pixels = 0.0f;
            bg.usable_patch_count = 2;
            bg.min_response = 1.0f;
        }
        previous_sequence_ = frame.sequence;
        previous_at_ = frame.captured_at;
        previous_epoch_ = frame.observation_epoch;
        return Aim::process(frame);
    }
    void reset() {
        Aim::reset(); previous_sequence_ = 0; previous_epoch_ = 0; previous_at_ = {};
    }
private:
    std::uint64_t previous_sequence_ = 0;
    std::uint64_t previous_epoch_ = 0;
    std::chrono::steady_clock::time_point previous_at_{};
};

// 历史 X-only 范围的整数 Y 指纹保留为诊断；独立方向、几何和二维上限仍为硬合同。
void record_historical_y(std::uint64_t sequence, int actual, int historical, const char* context) {
    if (actual != historical) {
        std::cout << "[历史Y差异] " << context << " sequence=" << sequence
                  << " actual=" << actual << " historical=" << historical << '\n';
    }
}

void test_status_transition_logs_are_limited() {
    Log::shutdown();
    LogConfig log_config;
    log_config.enable_console = false;
    log_config.enable_file = false;
    log_config.enable_ringbuf = true;
    log_config.ringbuf_capacity = 32;
    Log::init(log_config);

    Aim aim(AimConfig{});
    const auto base = std::chrono::steady_clock::now();
    const AimFrame zero_sequence = make_frame(0, base);
    expect(aim.process(zero_sequence).status == AimStatus::INVALID_INPUT,
           "日志回归首个非法帧必须返回 INVALID_INPUT");
    expect(aim.process(zero_sequence).status == AimStatus::INVALID_INPUT,
           "日志回归重复非法帧必须保持 INVALID_INPUT");

    AimFrame first = make_frame(1, base);
    expect(aim.process(first).status == AimStatus::SUCCESS,
           "日志回归合法帧必须从 INVALID_INPUT 恢复");
    AimFrame second = make_frame(2, base + std::chrono::milliseconds(1));
    expect(aim.process(second).status == AimStatus::SUCCESS,
           "日志回归连续成功帧必须保持 SUCCESS");
    AimFrame duplicate = make_frame(
        2, base + std::chrono::milliseconds(2));
    expect(aim.process(duplicate).status == AimStatus::INVALID_INPUT,
           "日志回归重复序号必须重新进入 INVALID_INPUT");

    const auto lines = Log::get_ring_buffer();
    expect(contains_log_text(lines, "Aim 已初始化"),
           "Aim 初始化必须留下单次 INFO 证据");
    expect(count_log_text(
               lines, "Aim 状态变化: NOT_RUN -> INVALID_INPUT") == 1,
           "重复 INVALID_INPUT 不得重复写 WARN");
    expect(count_log_text(
               lines, "Aim 状态变化: INVALID_INPUT -> SUCCESS") == 1,
           "从非法输入恢复必须只写一次 INFO");
    expect(count_log_text(
               lines, "Aim 状态变化: SUCCESS -> INVALID_INPUT") == 1,
           "再次失败必须形成新的单次 WARN 状态转换");
    expect(contains_log_text(lines, "reason=sequence 为 0"),
           "INVALID_INPUT 日志必须包含可诊断原因");
    Log::shutdown();
}

void test_invalid_input() {
    Aim aim(AimConfig{});
    const AimResult result = aim.process(AimFrame{});
    expect(result.status == AimStatus::INVALID_INPUT,
           "空 AimFrame 必须返回 INVALID_INPUT");
}

void test_frame_order_contract() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now();
    AimFrame first = make_frame(1, base);
    first.control_at = base + std::chrono::milliseconds(10);
    first.detections = {body(180.0f, 160.0f)};
    expect(aim.process(first).status == AimStatus::SUCCESS,
           "首个有序帧必须处理成功");

    AimFrame duplicate = make_frame(1, base + std::chrono::milliseconds(1));
    expect(aim.process(duplicate).status == AimStatus::INVALID_INPUT,
           "重复帧序号必须拒绝，不能重复更新状态估计");
    AimFrame older_time = make_frame(2, base - std::chrono::milliseconds(1));
    expect(aim.process(older_time).status == AimStatus::INVALID_INPUT,
           "倒退的采集时间必须拒绝，不能用最小 dt 掩盖乱序");
    AimFrame invalid_control_time = make_frame(
        2, base + std::chrono::milliseconds(2));
    invalid_control_time.control_at =
        invalid_control_time.captured_at - std::chrono::milliseconds(1);
    expect(aim.process(invalid_control_time).status == AimStatus::INVALID_INPUT,
           "显式控制时刻早于采集时刻必须拒绝，不能产生负观测年龄");

    AimFrame older_control_time = make_frame(
        2, base + std::chrono::milliseconds(2));
    older_control_time.control_at = base + std::chrono::milliseconds(8);
    expect(aim.process(older_control_time).status == AimStatus::INVALID_INPUT,
           "倒退的控制时刻必须拒绝，不能破坏命令历史单调顺序");

    AimFrame second = make_frame(2, base + std::chrono::milliseconds(4));
    second.control_at = base + std::chrono::milliseconds(12);
    second.detections = {body(182.0f, 160.0f)};
    expect(aim.process(second).status == AimStatus::SUCCESS,
           "拒绝乱序帧后，后续合法帧仍应继续处理");
}

void test_head_body_merge_and_confirmation() {
    AimConfig config;
    config.min_confirmed_hits = 2;
    config.deadzone_pixels = 0.0f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now();

    AimFrame first = make_frame(1, base);
    first.detections = {body(220.0f, 170.0f), head(220.0f, 140.0f)};
    const AimResult first_result = aim.process(first);
    expect(first_result.status == AimStatus::SUCCESS,
           "首帧 Aim 处理应成功");
    expect(!first_result.has_target,
           "未达到确认命中数的轨迹不能成为目标");

    AimFrame second = make_frame(2, base + std::chrono::milliseconds(4));
    second.detections = {body(222.0f, 170.0f), head(222.0f, 140.0f)};
    const AimResult second_result = aim.process(second);
    expect(second_result.has_target,
           "连续两帧命中后应产生确认目标");
    expect(second_result.target.aim_x >= second_result.target.x1 &&
           second_result.target.aim_x <= second_result.target.x2 &&
           std::fabs(second_result.target.aim_y - 158.0f) < 0.1f,
           "身体和头部框应归并，但基础瞄点必须服从统一高度参数");
    expect(second_result.has_command,
           "目标超出死区时应产生移动命令");
}

void test_selected_target_exposes_only_current_matched_observation() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);

    AimFrame detected = make_frame(1, base);
    detected.detections = {
        body_box(210.0f, 170.0f, 50.0f, 90.0f),
        head_box(210.0f, 140.0f, 16.0f, 18.0f)};
    const AimResult matched = aim.process(detected);
    expect(matched.has_target &&
               matched.target.matched_observation_valid &&
               std::fabs(matched.target.matched_observation_x1 - 185.0f) <
                   0.001f &&
               std::fabs(matched.target.matched_observation_y1 - 125.0f) <
                   0.001f &&
               std::fabs(matched.target.matched_observation_x2 - 235.0f) <
                   0.001f &&
               std::fabs(matched.target.matched_observation_y2 - 215.0f) <
                   0.001f &&
               !matched.target.matched_observation_head_only &&
               matched.target.matched_observation_aim_from_head,
           "公开目标快照必须精确保留当前关联的 body 框与 head 瞄点语义");

    AimFrame lost = make_frame(2, base + std::chrono::milliseconds(4));
    const AimResult predicted = aim.process(lost);
    expect(predicted.has_target && predicted.target.predicted &&
               !predicted.target.matched_observation_valid &&
               predicted.target.matched_observation_x1 == 0.0f &&
               predicted.target.matched_observation_y1 == 0.0f &&
               predicted.target.matched_observation_x2 == 0.0f &&
               predicted.target.matched_observation_y2 == 0.0f &&
               !predicted.target.matched_observation_head_only &&
               !predicted.target.matched_observation_aim_from_head,
           "预测续帧不得把上一帧 Observation 冒充为当前检测证据");
}

void test_short_loss_keeps_track_id() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.max_lost_frames = 3;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now();

    AimFrame first = make_frame(1, base);
    first.detections = {body(210.0f, 160.0f)};
    const AimResult detected = aim.process(first);
    expect(detected.has_target, "单次命中配置下应立即确认轨迹");

    AimFrame lost = make_frame(2, base + std::chrono::milliseconds(4));
    const AimResult predicted = aim.process(lost);
    expect(predicted.has_target && predicted.target.predicted,
           "短时丢框应输出降权预测目标");
    expect(predicted.target.track_id == detected.target.track_id,
           "短时丢框不得更换 track_id");
    expect(!predicted.has_command,
           "预测关闭时可以保留轨迹身份，但不得输出丢失轨迹控制命令");
}

void test_head_only_uses_parameterized_aim_region() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.body_aim_height_ratio = 0.25f;
    config.body_aim_range_percent = 40.0f;
    Aim aim(config);
    AimFrame frame = make_frame(
        1, std::chrono::steady_clock::now() + std::chrono::seconds(1));
    frame.detections = {head(200.0f, 140.0f)};
    const AimResult result = aim.process(frame);
    // head(200,140) 为 14x14 (y1=133, y2=147)；默认 head_only 瞄点比例为 0.54 (133 + 14*0.54 = 140.56)，
    // 禁止复用 body_aim_height_ratio (0.25) 导致打到头皮上方空枪。
    expect(result.has_target && result.has_command &&
               std::fabs(result.target.base_aim_x - 200.0f) < 0.1f &&
               std::fabs(result.target.base_aim_y - (133.0f + 14.0f * 0.54f)) < 0.1f &&
               result.target.base_aim_x >= result.target.x1 &&
               result.target.base_aim_x <= result.target.x2,
           "单独头框必须正常确认，并使用头框中部偏下比例而非身体比例");
}

void test_command_limit_and_reset() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.counts_per_pixel_x = 10.0f;
    config.counts_per_pixel_y = 10.0f;
    config.max_counts_per_frame = 12.0f;
    config.acquisition_range_percent = 150.0f;
    Aim aim(config);
    const auto now = std::chrono::steady_clock::now();
    AimFrame frame = make_frame(1, now);
    frame.detections = {body(300.0f, 300.0f)};
    const AimResult result = aim.process(frame);
    expect(result.has_command &&
           std::hypot(static_cast<float>(result.command.dx_counts),
                      static_cast<float>(result.command.dy_counts)) <= 12.0f,
           "AimCommand 必须执行二维向量单帧 counts 限幅");

    aim.reset();
    AimFrame empty = make_frame(2, now + std::chrono::milliseconds(4));
    const AimResult after_reset = aim.process(empty);
    expect(!after_reset.has_target && !after_reset.has_command,
           "reset 后不得复用旧目标或旧命令状态");
}

void test_output_slew_limits_command_growth_in_time_domain() {
    const auto make_config = [](float slew) {
        AimConfig config;
        config.min_confirmed_hits = 1;
        config.deadzone_pixels = 0.0f;
        config.smoothing = 0.475f;
        config.counts_per_pixel_x = 1.0f;
        config.counts_per_pixel_y = 1.0f;
        config.max_counts_per_frame = 12.0f;
        config.acquisition_range_percent = 150.0f;
        config.body_aim_height_ratio = 0.5f;
        config.body_aim_range_percent = 100.0f;
        config.soft_zone_radius_percent = 0.0f;
        config.enable_delay_compensation = false;
        config.enable_prediction = false;
        config.output_slew_counts_per_second = slew;
        return config;
    };
    const auto run_sequence = [&](float slew, std::vector<float> target_xs) {
        Aim aim(make_config(slew));
        const auto start =
            std::chrono::steady_clock::now() + std::chrono::seconds(1);
        std::vector<int> commands;
        for (std::size_t i = 0; i < target_xs.size(); ++i) {
            const auto at = start + std::chrono::microseconds(
                static_cast<std::int64_t>(i) * 4167);
            AimFrame frame = make_frame(i + 1, at);
            frame.control_at = at + std::chrono::milliseconds(1);
            frame.lock_active = true;
            frame.detections = {body(target_xs[i], 160.0f)};
            const AimResult result = aim.process(frame);
            commands.push_back(result.command.dx_counts);
        }
        return commands;
    };

    // 关闭斜坡：首帧即可到二维上限，保持既有契约。
    const auto disabled = run_sequence(0.0f, std::vector<float>(16, 200.0f));
    expect(!disabled.empty() && std::abs(disabled.front()) == 12,
           "斜坡关闭时首帧仍必须直接到 12 counts 二维上限");

    // 开启 240 counts/s：4.167ms 控制步每帧最多增长 1 count，约 12 帧到满幅。
    const auto enabled = run_sequence(240.0f, std::vector<float>(20, 200.0f));
    expect(enabled.size() == 20 && std::abs(enabled[0]) <= 2 && std::abs(enabled[0]) >= 1,
           "斜坡开启后首帧不得直接到满幅，应只按 dt 增长 1 count 左右");
    expect(std::abs(enabled[2]) <= 4, "前三帧命令增长必须受 240 counts/s 限制");
    expect(std::abs(enabled[19]) == 12, "持续同向误差最终必须回到二维上限");

    // 减速/归零不受斜坡限制：误差缩小后命令必须立即下降，不能延迟制动。
    const std::vector<float> brake_targets{
        200.0f, 200.0f, 200.0f, 200.0f, 200.0f, 200.0f, 200.0f,
        200.0f, 200.0f, 200.0f, 200.0f, 200.0f, 170.0f};
    const auto brake = run_sequence(240.0f, brake_targets);
    const auto brake_disabled = run_sequence(0.0f, brake_targets);
    expect(brake.size() == 13 && std::abs(brake[11]) == 12 &&
               brake[12] == brake_disabled[12] && brake[12] < brake[11],
           "斜坡只限制增长，误差缩小时的减速必须立即生效");

    // 换向必须先归零，不得在同一帧从 +12 跳到负值。
    const auto reverse = run_sequence(
        240.0f, std::vector<float>{200.0f, 200.0f, 200.0f, 200.0f, 200.0f,
                                   200.0f, 200.0f, 200.0f, 200.0f, 200.0f,
                                   200.0f, 200.0f, 120.0f, 120.0f, 120.0f});
    expect(reverse.size() == 15 && reverse[11] == 12 && reverse[12] == 0 &&
               reverse[13] < 0,
           "换向帧必须先归零，再按斜坡反向加速");

    // 第 25 轮 M10 0-0 手枪局回归：单帧斜坡步长 < 1 count（如生产配置 140 counts/s @ 240Hz = 0.583）时，
    // 不得被整数截断反复打回 0/1 死锁，必须按 140 counts/s 在 ~50ms（14 帧）内稳定爬升至 max_counts_per_frame=7。
    {
        AimConfig cfg = make_config(140.0f);
        cfg.max_counts_per_frame = 7.0f;
        Aim aim(cfg);
        const auto start = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        std::vector<int> subpixel_cmds;
        for (std::size_t i = 0; i < 18; ++i) {
            const auto at = start + std::chrono::microseconds(static_cast<std::int64_t>(i) * 4167);
            AimFrame frame = make_frame(i + 1, at);
            frame.control_at = at + std::chrono::milliseconds(1);
            frame.lock_active = true;
            frame.detections = {body(230.0f, 160.0f)};
            subpixel_cmds.push_back(aim.process(frame).command.dx_counts);
        }
        expect(subpixel_cmds.size() == 18 && subpixel_cmds[0] <= 1 && subpixel_cmds[13] == 7 &&
                   subpixel_cmds[17] == 7,
               "140 counts/s @ 240Hz（单帧增量 <1 count）不得被量化截断卡死在 0/1，应在 ~50ms 内平滑爬升至满幅 7");
    }
}

void test_tracking_deadzone_keeps_x_independent_of_y_error() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.400f;
    config.max_counts_per_frame = 14.0f;
    config.acquisition_range_percent = 100.0f;
    config.body_aim_height_ratio = 0.50f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = false;
    const auto captured_at =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);

    const auto run = [&](float center_y) {
        Aim aim(config);
        AimFrame frame = make_frame(1, captured_at);
        frame.control_at = captured_at + std::chrono::milliseconds(1);
        frame.lock_active = true;
        frame.detections = {body(164.5f, center_y)};
        return aim.process(frame);
    };

    const AimResult centered_y = run(160.0f);
    const AimResult offset_y = run(180.0f);
    expect(centered_y.has_target && offset_y.has_target &&
               std::fabs(centered_y.target.base_aim_x -
                         offset_y.target.base_aim_x) < 0.0001f &&
               std::fabs(centered_y.target.base_aim_y -
                         offset_y.target.base_aim_y) > 1.0f &&
               std::hypot(
                   static_cast<float>(centered_y.command.dx_counts),
                   static_cast<float>(centered_y.command.dy_counts)) <
                   config.max_counts_per_frame &&
               std::hypot(
                   static_cast<float>(offset_y.command.dx_counts),
                   static_cast<float>(offset_y.command.dy_counts)) <
                   config.max_counts_per_frame,
           "deadzone 分轴回归必须只改变 Y 输入、保持同一 X 基础点，且不"
           "进入二维 14-count 限幅");
    expect(std::fabs(centered_y.control.proportional_x_counts -
                     offset_y.control.proportional_x_counts) < 0.0001f &&
               std::fabs(centered_y.control.filtered_x_counts -
                         offset_y.control.filtered_x_counts) < 0.0001f &&
               centered_y.command.dx_counts == offset_y.command.dx_counts,
           "prediction-off tracking 的同一 X 误差不得因起跳 Y 误差改变而"
           "得到不同 X 比例/滤波/整数命令；centered/offset dx=" +
               std::to_string(centered_y.command.dx_counts) + "/" +
               std::to_string(offset_y.command.dx_counts));
}

void test_tracking_vector_limit_preserves_y_when_x_saturates() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.400f;
    config.max_counts_per_frame = 14.0f;
    config.acquisition_range_percent = 100.0f;
    config.body_aim_height_ratio = 0.50f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = false;
    const auto base =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);

    struct Trace {
        std::vector<int> y_commands;
        std::vector<int> controller_dt_microseconds;
        bool used_full_x_budget = false;
        float base_y = 0.0f;
    };
    const auto run = [&](float center_x) {
        Aim aim(config);
        Trace trace;
        for (int index = 0; index < 20; ++index) {
            AimFrame frame = make_frame(
                static_cast<std::uint64_t>(index + 1),
                base + std::chrono::microseconds(index * 4167));
            frame.control_at =
                frame.captured_at + std::chrono::milliseconds(1);
            frame.lock_active = true;
            frame.detections = {
                body(index < 12 ? center_x : 160.0f, 190.0f)};
            const AimResult result = aim.process(frame);
            expect(result.has_target,
                   "二维限幅分轴回归必须逐帧保留合法目标");
            if (!result.has_target) continue;
            trace.base_y = result.target.base_aim_y;
            trace.y_commands.push_back(result.command.dy_counts);
            trace.controller_dt_microseconds.push_back(
                static_cast<int>(std::lround(
                    result.control.controller_dt_ms * 1000.0f)));
            const float command_magnitude = std::hypot(
                static_cast<float>(result.command.dx_counts),
                static_cast<float>(result.command.dy_counts));
            const double limit =
                static_cast<double>(config.max_counts_per_frame);
            const double y_command =
                static_cast<double>(result.command.dy_counts);
            const int x_budget = static_cast<int>(std::floor(std::sqrt(
                std::max(0.0, limit * limit - y_command * y_command))));
            trace.used_full_x_budget = trace.used_full_x_budget ||
                (index < 12 && result.command.dx_counts != 0 &&
                 std::abs(result.command.dx_counts) == x_budget &&
                 std::fabs(
                     result.control.desired_before_reverse_x_counts) >
                     static_cast<float>(x_budget));
            expect(command_magnitude <= config.max_counts_per_frame,
                   "Y 优先分配仍必须保持二维 14-count 欧氏上限");
        }
        return trace;
    };

    const Trace y_only = run(160.0f);
    const Trace x_and_y = run(190.0f);
    expect(x_and_y.used_full_x_budget &&
               std::fabs(y_only.base_y - x_and_y.base_y) < 0.0001f &&
               y_only.controller_dt_microseconds ==
                   x_and_y.controller_dt_microseconds,
           "二维限幅分轴回归必须实际进入饱和并只改变 X 输入");
    const auto format_trace = [](const std::vector<int>& values) {
        std::ostringstream stream;
        for (std::size_t index = 0; index < values.size(); ++index) {
            if (index != 0) stream << ',';
            stream << values[index];
        }
        return stream.str();
    };
    expect(y_only.y_commands == x_and_y.y_commands,
           "prediction-off tracking 的二维饱和不得让 X 挤占同一 Y 命令；"
           "y-only/x-and-y=" + format_trace(y_only.y_commands) + "/" +
               format_trace(x_and_y.y_commands));
}

void test_tracking_vector_limit_respects_continuous_and_integer_boundary() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 10.0f;
    config.counts_per_pixel_y = 1.0f;
    config.max_counts_per_frame = 9.055384635925293f;
    config.acquisition_range_percent = 100.0f;
    config.body_aim_height_ratio = 0.50f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = false;
    const auto captured_at =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);

    AimConfig continuous_config = config;
    continuous_config.counts_per_pixel_y = 22.0f / 21.0f;
    continuous_config.max_counts_per_frame = 14.0f;
    Aim continuous_aim(continuous_config);
    AimFrame continuous_frame = make_frame(1, captured_at);
    continuous_frame.control_at =
        captured_at + std::chrono::milliseconds(1);
    continuous_frame.lock_active = true;
    continuous_frame.detections = {body(180.0f, 170.0f)};
    const AimResult continuous = continuous_aim.process(continuous_frame);
    const double continuous_magnitude = std::hypot(
        static_cast<double>(continuous.control.filtered_x_counts), 11.0);
    expect(continuous.has_target && continuous.command.dy_counts == 11,
           "连续二维限幅回归必须构造 frozen Y=11 count 的公开边界");
    expect(continuous_magnitude <= 14.0,
           "连续 X 预算回写 float 后仍必须位于 14-count 圆盘内，不能"
           "等到整数层才修正；magnitude=" +
               std::to_string(continuous_magnitude));

    Aim boundary_aim(config);
    AimFrame boundary_frame = make_frame(1, captured_at);
    boundary_frame.control_at =
        captured_at + std::chrono::milliseconds(1);
    boundary_frame.lock_active = true;
    boundary_frame.detections = {body(180.0f, 161.0f)};
    const AimResult boundary = boundary_aim.process(boundary_frame);
    const double boundary_magnitude = std::hypot(
        static_cast<double>(boundary.command.dx_counts),
        static_cast<double>(boundary.command.dy_counts));
    expect(boundary.has_target && boundary.command.dx_counts != 0 &&
               boundary.command.dy_counts != 0,
           "非整数二维限幅回归必须覆盖 X/Y 均非零的整数格点");
    expect(boundary_magnitude <=
               static_cast<double>(config.max_counts_per_frame),
           "非整数二维上限在量化后仍不得因 float sqrt 舍入越界；"
           "magnitude/max=" + std::to_string(boundary_magnitude) + "/" +
               std::to_string(config.max_counts_per_frame));

    config.max_counts_per_frame = 0.75f;
    Aim sub_count_aim(config);
    AimFrame sub_count_frame = make_frame(
        1, captured_at + std::chrono::milliseconds(10));
    sub_count_frame.control_at =
        sub_count_frame.captured_at + std::chrono::milliseconds(1);
    sub_count_frame.lock_active = true;
    sub_count_frame.detections = {body(180.0f, 161.0f)};
    const AimResult sub_count = sub_count_aim.process(sub_count_frame);
    expect(sub_count.has_target && sub_count.command.dx_counts == 0 &&
               sub_count.command.dy_counts == 0,
           "小于 1 count 的合法二维上限不得放行任一非零整数命令");
}

void test_source_pixel_scale_controls_mouse_counts() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.counts_per_pixel_x = 1.0f;
    config.counts_per_pixel_y = 1.0f;
    config.max_counts_per_frame = 1000.0f;
    Aim local_aim(config);
    Aim network_aim(config);

    const auto now = std::chrono::steady_clock::now();
    AimFrame local_frame = make_frame(1, now);
    local_frame.detections = {body(180.0f, 160.0f)};
    const AimResult local_result = local_aim.process(local_frame);

    AimFrame network_frame = make_frame(1, now);
    network_frame.source_pixels_per_roi_pixel_x = 4.0f;
    network_frame.source_pixels_per_roi_pixel_y = 4.0f;
    network_frame.detections = {body(165.0f, 160.0f)};
    const AimResult network_result = network_aim.process(network_frame);
    expect(local_result.has_command && network_result.has_command &&
               local_result.command.dx_counts == 20 &&
               network_result.command.dx_counts == 20,
           "本机 20 个主机像素与辅机 5 个四倍缩放像素必须生成相同 counts");
}

void test_global_head_body_assignment() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    Aim aim(config);
    const auto now = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);

    AimFrame frame = make_frame(1, now);
    // 168 头框可属于两个人，125 头框只属于左侧人物。局部分配会先把 168
    // 给左侧人物并让右侧身体失去头框；全局分配应选择 125->左、168->右。
    frame.detections = {
        body_box(150.0f, 160.0f, 60.0f, 80.0f),
        body_box(180.0f, 160.0f, 40.0f, 80.0f),
        head(168.0f, 136.0f),
        head(125.0f, 136.0f)};
    const AimResult result = aim.process(frame);
    expect(result.has_target,
           "头身归并必须做全局一对一分配，基础点仍由身体框参数决定");
}

void test_head_body_normalized_aim_stays_stable() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);

    AimFrame with_head = make_frame(1, base);
    with_head.detections = {
        body_box(180.0f, 170.0f, 80.0f, 120.0f),
        head(184.0f, 128.0f)};
    const AimResult first = aim.process(with_head);

    AimFrame body_only = make_frame(
        2, base + std::chrono::milliseconds(10));
    body_only.detections = {
        body_box(182.0f, 170.0f, 80.0f, 120.0f)};
    const AimResult second = aim.process(body_only);

    AimFrame body_only_again = make_frame(
        3, base + std::chrono::milliseconds(20));
    body_only_again.detections = {
        body_box(184.0f, 170.0f, 80.0f, 120.0f)};
    const AimResult third = aim.process(body_only_again);

    expect(first.has_target && second.has_target && third.has_target &&
               std::fabs(second.target.aim_y - first.target.aim_y) < 0.5f &&
               std::fabs(third.target.aim_y - first.target.aim_y) < 0.5f &&
               second.target.aim_x >= second.target.x1 &&
               second.target.aim_x <= second.target.x2 &&
               second.target.aim_y >= second.target.y1 &&
               second.target.aim_y <= second.target.y2 &&
               third.target.aim_x >= third.target.x1 &&
               third.target.aim_x <= third.target.x2 &&
               third.target.aim_y >= third.target.y1 &&
               third.target.aim_y <= third.target.y2,
           "头框连续缺失时必须保留身体框归一化瞄点，不能上下切回身体默认点");
}

void test_body_shape_jitter_keeps_base_on_current_track_anchor() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    float maximum_settled_error = 0.0f;
    float settled_error_sum = 0.0f;
    int settled_frames = 0;

    for (int index = 0; index < 120; ++index) {
        const float phase = (index % 2) == 0 ? -1.0f : 1.0f;
        const float width = phase < 0.0f ? 34.0f : 46.0f;
        const float height = phase < 0.0f ? 84.0f : 100.0f;
        // 人物真实控制锚点固定在 (160,160)，检测框因步态在宽高、中心和
        // 上下边缘间交替；原始框内比例点会随模型外形抖动 ±2 px。
        const float observed_aim_x = 160.0f + phase * 2.0f;
        const float observed_aim_y = 160.0f + phase * 2.0f;
        const float center_y = observed_aim_y +
            height * (0.5f - config.body_aim_height_ratio);
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::milliseconds(index * 5));
        frame.detections = {
            body_box(observed_aim_x, center_y, width, height)};
        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "身体框形变回归必须持续保留确认目标");
        expect_current_horizontal_base(result, "身体框形变回归");
        if (index >= 20 && result.has_target) {
            const float error = std::hypot(
                result.target.base_aim_x - 160.0f,
                result.target.base_aim_y - 160.0f);
            maximum_settled_error = std::max(maximum_settled_error, error);
            settled_error_sum += error;
            ++settled_frames;
        }
    }

    const float mean_settled_error = settled_error_sum /
        static_cast<float>(settled_frames);
    expect(settled_frames > 0,
           "人物外形交替缩放必须覆盖当前 Track 锚点测量段，旧不可观测"
           "物理锚误差仅保留为诊断=" +
               std::to_string(mean_settled_error) + "/" +
               std::to_string(maximum_settled_error));
}

void test_body_shape_jitter_preserves_horizontal_velocity() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.acquisition_range_percent = 150.0f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    float settled_position_error_sum = 0.0f;
    float settled_velocity_error_sum = 0.0f;
    int settled_frames = 0;

    for (int index = 0; index < 160; ++index) {
        const float phase = (index % 2) == 0 ? -1.0f : 1.0f;
        const float true_aim_x = 100.0f + index * 0.6f;
        const float observed_aim_x = true_aim_x + phase * 2.0f;
        const float width = phase < 0.0f ? 34.0f : 46.0f;
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::milliseconds(index * 5));
        frame.detections = {
            body_box(observed_aim_x, 175.0f, width, 100.0f)};
        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "带框形变的匀速目标必须持续保留确认轨迹");
        expect_current_horizontal_base(result, "带框形变的匀速目标");
        if (index >= 40 && result.has_target) {
            settled_position_error_sum += std::fabs(
                result.target.base_aim_x - true_aim_x);
            settled_velocity_error_sum += std::fabs(
                result.target.velocity_x - 120.0f);
            ++settled_frames;
        }
    }

    const float mean_position_error = settled_position_error_sum /
        static_cast<float>(settled_frames);
    const float mean_velocity_error = settled_velocity_error_sum /
        static_cast<float>(settled_frames);
    expect(settled_frames > 0 && mean_velocity_error <= 20.0f,
           "当前 Track 锚点不得改变既有匀速速度估计，旧物理锚位置误差/"
           "速度误差=" +
               std::to_string(mean_position_error) + "/" +
               std::to_string(mean_velocity_error));
}

void test_coherent_center_jitter_keeps_base_on_current_track_anchor() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    std::vector<float> settled_base_x;
    int base_outside_frames = 0;

    for (int index = 0; index < 600; ++index) {
        // 人物真实控制锚点固定在 160；模型姿态却让左右边缘同向摆动。
        // 这种整框中心高频漂移会绕过“对边反向即形变”的旧判断，正是实机
        // Run 中基础点与框中心逐帧位移相关约 0.99 的未覆盖反例。
        const float phase = (index % 2) == 0 ? -1.0f : 1.0f;
        const float pose_jitter = phase * 1.50f;
        const float width = 42.0f + phase * 0.50f;
        const float height = 90.0f + phase * 0.60f;
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(index * 4167));
        frame.detections = {
            body_box(160.0f + pose_jitter, 175.0f, width, height)};
        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "整框中心形变回归必须持续保留确认目标");
        expect_current_horizontal_base(result, "整框中心形变回归");
        if (!result.has_target) continue;
        if (result.target.base_aim_x < result.target.x1 ||
            result.target.base_aim_x > result.target.x2 ||
            result.target.base_aim_y < result.target.y1 ||
            result.target.base_aim_y > result.target.y2) {
            ++base_outside_frames;
        }
        if (index >= 100) {
            settled_base_x.push_back(result.target.base_aim_x);
        }
    }

    std::vector<float> position_errors;
    std::vector<float> second_differences;
    for (std::size_t index = 0; index < settled_base_x.size(); ++index) {
        position_errors.push_back(std::fabs(settled_base_x[index] - 160.0f));
        if (index >= 2) {
            second_differences.push_back(std::fabs(
                settled_base_x[index] - 2.0f * settled_base_x[index - 1] +
                settled_base_x[index - 2]));
        }
    }
    std::sort(position_errors.begin(), position_errors.end());
    std::sort(second_differences.begin(), second_differences.end());
    const auto percentile = [](const std::vector<float>& values,
                               float fraction) {
        if (values.empty()) return 0.0f;
        const std::size_t index = std::min(
            values.size() - 1,
            static_cast<std::size_t>(values.size() * fraction));
        return values[index];
    };
    const float error_p95 = percentile(position_errors, 0.95f);
    const float second_p95 = percentile(second_differences, 0.95f);
    expect(!settled_base_x.empty(),
           "整框同向漂移必须覆盖当前 Track 锚点；旧不可观测物理锚位置/"
           "二阶量仅作诊断=" + std::to_string(error_p95) + "/" +
               std::to_string(second_p95));
    expect(base_outside_frames == 0,
           "抑制整框中心形变后基础点仍必须逐帧位于身体框内");
}

void test_coherent_center_jitter_preserves_horizontal_velocity() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.acquisition_range_percent = 150.0f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    std::vector<float> settled_base_x;
    float position_error_sum = 0.0f;
    float velocity_error_sum = 0.0f;
    int settled_frames = 0;

    for (int index = 0; index < 240; ++index) {
        const float phase = (index % 2) == 0 ? -1.0f : 1.0f;
        const float true_aim_x = 100.0f + index * 0.40f;
        const float pose_jitter = phase * 1.50f;
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(index * 4167));
        frame.detections = {body_box(
            true_aim_x + pose_jitter, 175.0f,
            42.0f + phase * 0.50f,
            90.0f + phase * 0.60f)};
        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "移动整框中心形变回归必须持续保留确认目标");
        expect_current_horizontal_base(result, "移动整框中心形变回归");
        if (index < 60 || !result.has_target) continue;
        settled_base_x.push_back(result.target.base_aim_x);
        position_error_sum += std::fabs(
            result.target.base_aim_x - true_aim_x);
        velocity_error_sum += std::fabs(
            result.target.velocity_x - 96.0f);
        ++settled_frames;
    }

    std::vector<float> second_differences;
    for (std::size_t index = 2; index < settled_base_x.size(); ++index) {
        second_differences.push_back(std::fabs(
            settled_base_x[index] - 2.0f * settled_base_x[index - 1] +
            settled_base_x[index - 2]));
    }
    std::sort(second_differences.begin(), second_differences.end());
    const std::size_t p95_index = std::min(
        second_differences.size() - 1,
        static_cast<std::size_t>(second_differences.size() * 0.95f));
    const float mean_position_error = position_error_sum /
        static_cast<float>(settled_frames);
    const float mean_velocity_error = velocity_error_sum /
        static_cast<float>(settled_frames);
    const float second_p95 = second_differences[p95_index];
    expect(settled_frames > 0 && mean_velocity_error <= 20.0f,
           "当前 Track 锚点必须保留真实匀速速度估计，旧物理锚位置/速度/"
           "二阶量仅作诊断=" + std::to_string(mean_position_error) + "/" +
               std::to_string(mean_velocity_error) + "/" +
               std::to_string(second_p95));
}

void test_multiframe_pose_keeps_base_on_current_track_anchor() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    std::vector<float> settled_base_x;

    for (int index = 0; index < 720; ++index) {
        // 实机相邻残差并非每帧正负交替：人物一个步态内会连续 3～10 帧
        // 向同一方向形变，随后才回摆。使用 20 帧三角波复现这种慢整框
        // 漂移；真实控制锚点保持在 160，宽高变化提供明确的姿态证据。
        const int phase_index = index % 20;
        const float phase = phase_index <= 10
            ? -1.0f + static_cast<float>(phase_index) * 0.20f
            : 1.0f - static_cast<float>(phase_index - 10) * 0.20f;
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(index * 4167));
        frame.detections = {body_box(
            160.0f + phase * 1.50f, 175.0f,
            42.0f + phase * 0.50f,
            90.0f + phase * 0.60f)};
        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "多帧姿态形变回归必须持续保留确认目标");
        expect_current_horizontal_base(result, "多帧姿态形变回归");
        if (index >= 120 && result.has_target) {
            settled_base_x.push_back(result.target.base_aim_x);
        }
    }

    std::vector<float> position_errors;
    std::vector<float> second_differences;
    for (std::size_t index = 0; index < settled_base_x.size(); ++index) {
        position_errors.push_back(std::fabs(settled_base_x[index] - 160.0f));
        if (index >= 2) {
            second_differences.push_back(std::fabs(
                settled_base_x[index] - 2.0f * settled_base_x[index - 1] +
                settled_base_x[index - 2]));
        }
    }
    std::sort(position_errors.begin(), position_errors.end());
    std::sort(second_differences.begin(), second_differences.end());
    const auto percentile = [](const std::vector<float>& values,
                               float fraction) {
        if (values.empty()) return 0.0f;
        return values[std::min(
            values.size() - 1,
            static_cast<std::size_t>(values.size() * fraction))];
    };
    const float error_p95 = percentile(position_errors, 0.95f);
    const float second_p95 = percentile(second_differences, 0.95f);
    expect(!settled_base_x.empty(),
           "连续姿态形变必须覆盖当前 Track 锚点，旧物理锚位置/二阶量"
           "仅作诊断=" + std::to_string(error_p95) + "/" +
               std::to_string(second_p95));
}

void test_sparse_pose_keeps_base_on_current_track_anchor() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    std::vector<float> settled_base_x;

    for (int index = 0; index < 960; ++index) {
        // 实机最长形变段约 17 帧，且个别帧的两条边残差会短暂失去
        // 同向证据。中心和宽高仍来自同一姿态变化，真实锚点固定在 160。
        const int phase_index = index % 34;
        const float phase = phase_index <= 17
            ? -1.0f + static_cast<float>(phase_index) * (2.0f / 17.0f)
            : 1.0f - static_cast<float>(phase_index - 17) * (2.0f / 17.0f);
        const float evidence_gap = phase_index % 11 == 5 ? 0.35f : 0.0f;
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(index * 4167));
        frame.detections = {body_box(
            160.0f + phase * 3.0f + evidence_gap,
            175.0f,
            42.0f + phase * 1.6f,
            90.0f + phase * 1.8f)};
        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "长段姿态形变回归必须持续保留确认目标");
        expect_current_horizontal_base(result, "长段稀疏姿态形变回归");
        if (index >= 180 && result.has_target) {
            settled_base_x.push_back(result.target.base_aim_x);
        }
    }

    std::vector<float> position_errors;
    std::vector<float> second_differences;
    for (std::size_t index = 0; index < settled_base_x.size(); ++index) {
        position_errors.push_back(std::fabs(settled_base_x[index] - 160.0f));
        if (index >= 2) {
            second_differences.push_back(std::fabs(
                settled_base_x[index] - 2.0f * settled_base_x[index - 1] +
                settled_base_x[index - 2]));
        }
    }
    std::sort(position_errors.begin(), position_errors.end());
    std::sort(second_differences.begin(), second_differences.end());
    const auto percentile = [](const std::vector<float>& values,
                               float fraction) {
        if (values.empty()) return 0.0f;
        return values[std::min(
            values.size() - 1,
            static_cast<std::size_t>(values.size() * fraction))];
    };
    const float position_p95 = percentile(position_errors, 0.95f);
    const float second_p95 = percentile(second_differences, 0.95f);
    expect(!settled_base_x.empty(),
           "长段稀疏姿态形变必须覆盖当前 Track 锚点，旧物理锚位置/二阶"
           "量仅作诊断=" + std::to_string(position_p95) + "/" +
               std::to_string(second_p95));
}

void test_horizontal_reference_velocity_is_speed_independent() {
    // 同一个 240 Hz 几何观察器覆盖静止、双向慢移和最新实测约
    // 412 px/s 的高速档；速度只改变拟合斜率，不参与任何分支选择。
    constexpr std::array<float, 9> kMotionPerFrame{
        0.0f, 0.02f, -0.02f, 0.20f, -0.20f,
        0.80f, -0.80f, 1.70f, -1.70f};
    constexpr std::array<int, 3> kPosePeriods{20, 34, 40};
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    const auto percentile = [](const std::vector<float>& values,
                               float fraction) {
        if (values.empty()) return 0.0f;
        return values[std::min(
            values.size() - 1,
            static_cast<std::size_t>(values.size() * fraction))];
    };

    for (const int pose_period : kPosePeriods) {
        for (const float motion_per_frame : kMotionPerFrame) {
            AimConfig config;
            config.min_confirmed_hits = 1;
            config.deadzone_pixels = 0.0f;
            config.acquisition_range_percent = 150.0f;
            Aim aim(config);
            std::vector<float> position_errors;
            std::vector<float> velocity_errors;
            std::vector<float> second_differences;
            std::vector<float> base_points;
            std::vector<float> all_base_points;
            int horizontal_boundary_frames = 0;
            float maximum_warmup_position_error = 0.0f;
            std::uint64_t track_id = 0;
            const float start_x = motion_per_frame > 0.0f
                ? 30.0f : motion_per_frame < 0.0f ? 290.0f : 160.0f;

            for (int index = 0; index < 150; ++index) {
                const int half_period = pose_period / 2;
                const int phase_index = index % pose_period;
                const float pose_phase = phase_index <= half_period
                    ? -1.0f + static_cast<float>(phase_index) *
                        (2.0f / static_cast<float>(half_period))
                    : 1.0f - static_cast<float>(
                        phase_index - half_period) *
                        (2.0f / static_cast<float>(half_period));
                const float true_x = start_x +
                    static_cast<float>(index) * motion_per_frame;
                AimFrame frame = make_frame(
                    static_cast<std::uint64_t>(index + 1),
                    base + std::chrono::microseconds(
                        static_cast<long long>(index) * 4167));
                // 全程只有身体框，确保测试真正覆盖旧 8 px/s fallback，
                // 而不是由理想头框绕过 body-only 路径。
                frame.detections = {body_box(
                    true_x + pose_phase * 3.0f, 175.0f,
                    42.0f + pose_phase * 1.6f,
                    90.0f + pose_phase * 1.8f)};
                const AimResult result = aim.process(frame);
                expect(result.status == AimStatus::SUCCESS &&
                           result.has_target,
                       "X 趋势速度无关回归必须逐帧保留确认目标");
                expect_current_horizontal_base(
                    result, "跨姿态周期与运动尺度回归");
                if (!result.has_target) continue;
                if (track_id == 0) track_id = result.target.track_id;
                expect(result.target.track_id == track_id,
                       "X 趋势不得因人物移速或方向改变轨迹身份");
                all_base_points.push_back(result.target.base_aim_x);
                if (index >= 4 && index < 80) {
                    maximum_warmup_position_error = std::max(
                        maximum_warmup_position_error,
                        std::fabs(result.target.base_aim_x - true_x));
                }
                const float width = result.target.x2 - result.target.x1;
                const float ratio = width > 0.0f
                    ? (result.target.base_aim_x - result.target.x1) / width
                    : -1.0f;
                if (std::fabs(ratio - 0.25f) <= 0.0001f ||
                    std::fabs(ratio - 0.75f) <= 0.0001f) {
                    ++horizontal_boundary_frames;
                }
                if (index < 80) continue;

                position_errors.push_back(std::fabs(
                    result.target.base_aim_x - true_x));
                velocity_errors.push_back(std::fabs(
                    result.target.velocity_x - motion_per_frame * 240.0f));
                base_points.push_back(result.target.base_aim_x);
            }

            for (std::size_t index = 2; index < base_points.size(); ++index) {
                second_differences.push_back(std::fabs(
                    base_points[index] - 2.0f * base_points[index - 1] +
                    base_points[index - 2]));
            }
            float activation_second_maximum = 0.0f;
            for (std::size_t index = 4;
                 index <= 60 && index < all_base_points.size(); ++index) {
                activation_second_maximum = std::max(
                    activation_second_maximum,
                    std::fabs(all_base_points[index] -
                        2.0f * all_base_points[index - 1] +
                        all_base_points[index - 2]));
            }
            std::sort(position_errors.begin(), position_errors.end());
            std::sort(velocity_errors.begin(), velocity_errors.end());
            std::sort(second_differences.begin(), second_differences.end());
            const float error_p95 = percentile(position_errors, 0.95f);
            const float velocity_error_p95 =
                percentile(velocity_errors, 0.95f);
            const float second_p95 = percentile(second_differences, 0.95f);
            expect(velocity_error_p95 <= 12.0f &&
                       horizontal_boundary_frames == 0,
                   "历史 X 趋势只保留速度估计职责；当前 base 必须由 Track "
                   "锚点给出且不贴边，"
                   "周期/每帧位移/位置P95/速度P95/二阶P95/"
                   "预热最大误差/增长窗最大二阶/全程贴边帧=" +
                       std::to_string(pose_period) + "/" +
                       std::to_string(motion_per_frame) + "/" +
                       std::to_string(error_p95) + "/" +
                       std::to_string(velocity_error_p95) + "/" +
                       std::to_string(second_p95) + "/" +
                       std::to_string(maximum_warmup_position_error) + "/" +
                       std::to_string(activation_second_maximum) + "/" +
                       std::to_string(horizontal_boundary_frames));
        }
    }
}

void test_horizontal_reference_velocity_uses_capture_time_across_gaps() {
    constexpr std::array<int, 8> kIntervalsMicroseconds{
        4167, 4167, 8334, 4167, 12501, 4167, 4167, 8334};
    constexpr float kVelocityPixelsPerSecond = 120.0f;
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.acquisition_range_percent = 150.0f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    std::chrono::microseconds elapsed{};
    std::uint64_t sequence = 1;
    std::uint64_t track_id = 0;
    std::vector<float> position_errors;
    std::vector<float> velocity_errors;
    std::vector<float> base_points;
    int horizontal_boundary_frames = 0;

    for (int index = 0; index < 180; ++index) {
        const int interval = kIntervalsMicroseconds[
            static_cast<std::size_t>(index) % kIntervalsMicroseconds.size()];
        if (index > 0) {
            elapsed += std::chrono::microseconds(interval);
            sequence += static_cast<std::uint64_t>(
                std::max(1, static_cast<int>(std::lround(
                    static_cast<float>(interval) / 4167.0f))));
        }
        const float elapsed_seconds =
            static_cast<float>(elapsed.count()) / 1000000.0f;
        const float true_x = 40.0f +
            kVelocityPixelsPerSecond * elapsed_seconds;
        const int source_phase = static_cast<int>(sequence % 34);
        const float pose_phase = source_phase <= 17
            ? -1.0f + static_cast<float>(source_phase) * (2.0f / 17.0f)
            : 1.0f - static_cast<float>(source_phase - 17) *
                (2.0f / 17.0f);
        AimFrame frame = make_frame(sequence, base + elapsed);
        frame.detections = {body_box(
            true_x + pose_phase * 3.0f, 175.0f,
            25.6f + pose_phase * 0.8f,
            70.0f + pose_phase * 1.8f)};
        // 交替覆盖单帧、8 帧及 70 帧无头段。头框只是原始语义层，
        // 其出现/消失不能重置身体中心趋势或制造基础点阶跃。
        const int head_phase = index % 120;
        const bool head_missing = head_phase == 23 ||
            (head_phase >= 50 && head_phase < 58) ||
            (index >= 90 && index < 160);
        if (!head_missing) frame.detections.push_back(head(true_x, 145.0f));

        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "头框/交付缺口回归必须始终由身体实体维持确认目标");
        expect_current_horizontal_base(result, "头框与非等间隔交付回归");
        if (!result.has_target) continue;
        if (track_id == 0) track_id = result.target.track_id;
        expect(result.target.track_id == track_id,
               "头框与交付缺口不得生成第二轨迹或切换实体");
        if (index < 80) continue;

        position_errors.push_back(std::fabs(
            result.target.base_aim_x - true_x));
        velocity_errors.push_back(std::fabs(
            result.target.velocity_x - kVelocityPixelsPerSecond));
        base_points.push_back(result.target.base_aim_x);
        const float width = result.target.x2 - result.target.x1;
        const float ratio = width > 0.0f
            ? (result.target.base_aim_x - result.target.x1) / width : -1.0f;
        if (std::fabs(ratio - 0.25f) <= 0.0001f ||
            std::fabs(ratio - 0.75f) <= 0.0001f) {
            ++horizontal_boundary_frames;
        }
    }

    std::vector<float> second_differences;
    for (std::size_t index = 2; index < base_points.size(); ++index) {
        second_differences.push_back(std::fabs(
            base_points[index] - 2.0f * base_points[index - 1] +
            base_points[index - 2]));
    }
    std::sort(position_errors.begin(), position_errors.end());
    std::sort(velocity_errors.begin(), velocity_errors.end());
    std::sort(second_differences.begin(), second_differences.end());
    const auto percentile = [](const std::vector<float>& values,
                               float fraction) {
        return values[std::min(
            values.size() - 1,
            static_cast<std::size_t>(values.size() * fraction))];
    };
    const float error_p95 = percentile(position_errors, 0.95f);
    const float velocity_error_p95 = percentile(velocity_errors, 0.95f);
    const float second_p99 = percentile(second_differences, 0.99f);
    // 非等间隔交付下逐样本二阶包含 8～12 ms 合法时间跨度变化，故只约束
    // 其有界上限；位置和速度误差才是 timestamp 拟合的主验收量。
    expect(velocity_error_p95 <= 15.0f && horizontal_boundary_frames == 0,
           "历史趋势必须继续按真实时间估计速度；当前 base 独立使用 Track "
           "锚点跨过交付/头框缺口，"
           "位置P95/速度P95/二阶P99/贴边帧=" +
               std::to_string(error_p95) + "/" +
               std::to_string(velocity_error_p95) + "/" +
               std::to_string(second_p99) + "/" +
               std::to_string(horizontal_boundary_frames));
}

void test_current_base_tracks_reversal_without_boundary_inventory() {
    constexpr std::array<float, 3> kMotionPerFrame{0.20f, 0.80f, 1.70f};
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    for (const float speed_per_frame : kMotionPerFrame) {
        AimConfig config;
        config.min_confirmed_hits = 1;
        config.deadzone_pixels = 0.0f;
        config.acquisition_range_percent = 150.0f;
        Aim aim(config);
        float true_x = 40.0f;
        std::vector<float> recovered_errors;
        std::vector<float> base_points;
        int direction_changes = 0;
        int previous_direction = 0;
        int reversal_boundary_frames = 0;
        int wrong_direction_frames = 0;
        float maximum_reversal_error = 0.0f;

        for (int index = 0; index < 205; ++index) {
            const float motion_per_frame = index < 100
                ? speed_per_frame : -speed_per_frame;
            if (index > 0) true_x += motion_per_frame;
            const int phase_index = index % 34;
            const float pose_phase = phase_index <= 17
                ? -1.0f + static_cast<float>(phase_index) * (2.0f / 17.0f)
                : 1.0f - static_cast<float>(phase_index - 17) *
                    (2.0f / 17.0f);
            AimFrame frame = make_frame(
                static_cast<std::uint64_t>(index + 1),
                base + std::chrono::microseconds(
                    static_cast<long long>(index) * 4167));
            frame.detections = {body_box(
                true_x + pose_phase * 3.0f, 175.0f,
                25.6f + pose_phase * 0.8f,
                70.0f + pose_phase * 1.8f)};
            const AimResult result = aim.process(frame);
            expect(result.status == AimStatus::SUCCESS && result.has_target,
                   "不同运动尺度的 X 趋势换向必须逐帧保留确认目标");
            expect_current_horizontal_base(result, "不同运动尺度换向回归");
            if (!result.has_target) continue;

            if (index >= 100 && index < 156) {
                maximum_reversal_error = std::max(
                    maximum_reversal_error,
                    std::fabs(result.target.base_aim_x - true_x));
                const float width = result.target.x2 - result.target.x1;
                const float ratio = width > 0.0f
                    ? (result.target.base_aim_x - result.target.x1) / width
                    : -1.0f;
                if (std::fabs(ratio - 0.25f) <= 0.0001f ||
                    std::fabs(ratio - 0.75f) <= 0.0001f) {
                    ++reversal_boundary_frames;
                }
            }
            if (index >= 160) {
                recovered_errors.push_back(std::fabs(
                    result.target.base_aim_x - true_x));
            }
            if (index >= 80) {
                base_points.push_back(result.target.base_aim_x);
                if (base_points.size() >= 2) {
                    const float delta = base_points.back() -
                        base_points[base_points.size() - 2];
                    const int direction = delta > 0.10f ? 1 :
                        delta < -0.10f ? -1 : 0;
                    if (index >= 100 && index < 156 && direction > 0) {
                        ++wrong_direction_frames;
                    }
                    if (direction != 0) {
                        if (previous_direction != 0 &&
                            direction != previous_direction) {
                            ++direction_changes;
                        }
                        previous_direction = direction;
                    }
                }
            }
        }

        std::sort(recovered_errors.begin(), recovered_errors.end());
        const float recovered_p95 = recovered_errors[
            std::min(recovered_errors.size() - 1,
                     static_cast<std::size_t>(
                         recovered_errors.size() * 0.95f))];
        const float wrong_direction_distance =
            static_cast<float>(wrong_direction_frames) * speed_per_frame;
        expect(!recovered_errors.empty() && reversal_boundary_frames == 0,
               "当前 Track 锚点换向不得触碰水平安全内窗边界；历史 reference "
               "的滞后与方向变化不再作为 base 合同，"
               "每帧位移/最大换向误差/恢复P95/方向变化/贴边帧/"
               "错向距离=" +
                   std::to_string(speed_per_frame) + "/" +
                   std::to_string(maximum_reversal_error) + "/" +
                   std::to_string(recovered_p95) + "/" +
                   std::to_string(direction_changes) + "/" +
                   std::to_string(reversal_boundary_frames) + "/" +
                   std::to_string(wrong_direction_distance));
    }
}

void test_horizontal_unsupported_prediction_does_not_stick_at_range_boundary() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.acquisition_range_percent = 150.0f;
    config.body_aim_range_percent = 50.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    float true_x = 60.0f;
    int stop_boundary_frames = 0;
    int stop_boundary_run = 0;
    int maximum_stop_boundary_run = 0;
    float stop_total_variation = 0.0f;
    float previous_base_x = 0.0f;
    std::vector<float> stop_base_points;

    for (int index = 0; index < 220; ++index) {
        if (index > 0 && index < 100) true_x += 0.80f;
        if (index >= 160) true_x -= 0.80f;
        const int pose_sample = std::min(index, 99);
        const int phase_index = pose_sample % 34;
        const float pose_phase = phase_index <= 17
            ? -1.0f + static_cast<float>(phase_index) * (2.0f / 17.0f)
            : 1.0f - static_cast<float>(phase_index - 17) *
                (2.0f / 17.0f);
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(
                static_cast<long long>(index) * 4167));
        frame.detections = {body_box(
            true_x + pose_phase * 3.0f, 175.0f,
            16.0f + pose_phase * 0.5f,
            70.0f + pose_phase * 1.8f)};
        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "水平移动转停的 hidden-inventory 回归必须逐帧保留目标");
        if (!result.has_target) continue;
        if (index >= 100 && index < 160) {
            const float width = result.target.x2 - result.target.x1;
            const float ratio = width > 0.0f
                ? (result.target.base_aim_x - result.target.x1) / width
                : -1.0f;
            const bool boundary =
                std::fabs(ratio - 0.25f) <= 0.0001f ||
                std::fabs(ratio - 0.75f) <= 0.0001f;
            if (boundary) {
                ++stop_boundary_frames;
                ++stop_boundary_run;
                maximum_stop_boundary_run = std::max(
                    maximum_stop_boundary_run, stop_boundary_run);
            } else {
                stop_boundary_run = 0;
            }
            if (previous_base_x != 0.0f) {
                stop_total_variation += std::fabs(
                    result.target.base_aim_x - previous_base_x);
            }
            previous_base_x = result.target.base_aim_x;
            stop_base_points.push_back(result.target.base_aim_x);
        }
    }
    float maximum_stop_step = 0.0f;
    std::vector<float> stop_second_differences;
    for (std::size_t index = 1; index < stop_base_points.size(); ++index) {
        maximum_stop_step = std::max(
            maximum_stop_step,
            std::fabs(stop_base_points[index] - stop_base_points[index - 1]));
        if (index >= 2) {
            stop_second_differences.push_back(std::fabs(
                stop_base_points[index] - 2.0f * stop_base_points[index - 1] +
                stop_base_points[index - 2]));
        }
    }
    std::sort(stop_second_differences.begin(), stop_second_differences.end());
    const float stop_second_p95 = stop_second_differences[
        std::min(stop_second_differences.size() - 1,
                 static_cast<std::size_t>(
                     stop_second_differences.size() * 0.95f))];
    expect(stop_boundary_frames <= 5 && maximum_stop_boundary_run <= 5 &&
               stop_total_variation <= 6.5f && maximum_stop_step <= 1.10f &&
               stop_second_p95 <= 0.30f,
           "连续观测不再支持旧 X 预测时，基础点不得在水平内窗边界"
           "长期驻留或以阶跃释放，贴边帧/最长贴边/总变差/最大步长/"
           "二阶P95=" +
               std::to_string(stop_boundary_frames) + "/" +
               std::to_string(maximum_stop_boundary_run) + "/" +
               std::to_string(stop_total_variation) + "/" +
               std::to_string(maximum_stop_step) + "/" +
               std::to_string(stop_second_p95));

    // 实机 20260825-132050 的 1157～1178 帧并非完全静止框：人物主体
    // 中心只剩远小于旧趋势的姿态位移，而宽高共同形变仍让 OLS 保护窗
    // 持续有效。旧用例把姿态也冻结，只能覆盖 predict_tracks() 的库存；
    // 本段要求基础点跟随当前共同边，不能继续消费失去观测支持的 OLS 外推。
    Aim active_pose_aim(config);
    float active_pose_true_x = 60.0f;
    int active_pose_boundary_frames = 0;
    int active_pose_boundary_run = 0;
    int maximum_active_pose_boundary_run = 0;
    float active_pose_relative_variation = 0.0f;
    float active_pose_maximum_relative_step = 0.0f;
    float active_pose_maximum_relative_error = 0.0f;
    float previous_active_pose_relative_error = 0.0f;
    bool active_pose_stop_started = false;
    for (int index = 0; index < 180; ++index) {
        if (index > 0 && index < 100) active_pose_true_x += 0.80f;
        const int phase_index = index % 34;
        const float pose_phase = phase_index <= 17
            ? -1.0f + static_cast<float>(phase_index) * (2.0f / 17.0f)
            : 1.0f - static_cast<float>(phase_index - 17) *
                (2.0f / 17.0f);
        const float observed_center_x =
            active_pose_true_x + pose_phase * 0.21f;
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(
                static_cast<long long>(index) * 4167));
        frame.detections = {body_box(
            observed_center_x, 175.0f,
            16.0f + pose_phase * 0.4f,
            70.0f + pose_phase * 1.8f)};
        const AimResult result = active_pose_aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "姿态仍活动的水平移动转停回归必须逐帧保留目标");
        if (!result.has_target || index < 100 || index >= 160) continue;
        const float width = result.target.x2 - result.target.x1;
        const float ratio = width > 0.0f
            ? (result.target.base_aim_x - result.target.x1) / width : -1.0f;
        const bool boundary =
            std::fabs(ratio - 0.25f) <= 0.0001f ||
            std::fabs(ratio - 0.75f) <= 0.0001f;
        if (boundary) {
            ++active_pose_boundary_frames;
            ++active_pose_boundary_run;
            maximum_active_pose_boundary_run = std::max(
                maximum_active_pose_boundary_run, active_pose_boundary_run);
        } else {
            active_pose_boundary_run = 0;
        }
        const float relative_error =
            result.target.base_aim_x - observed_center_x;
        active_pose_maximum_relative_error = std::max(
            active_pose_maximum_relative_error, std::fabs(relative_error));
        // 三次原始共同边和 15 ms 渐入最多占前四帧；总变差/阶跃从证据
        // 完整生效后统计，贴边和最大偏差仍覆盖整个转停区间。
        if (index >= 104 && active_pose_stop_started) {
            const float relative_step = std::fabs(
                relative_error - previous_active_pose_relative_error);
            active_pose_relative_variation += relative_step;
            active_pose_maximum_relative_step = std::max(
                active_pose_maximum_relative_step, relative_step);
        }
        previous_active_pose_relative_error = relative_error;
        active_pose_stop_started = index >= 103;
    }
    expect(active_pose_boundary_frames == 0 &&
               maximum_active_pose_boundary_run == 0 &&
               active_pose_relative_variation <= 4.0f &&
               active_pose_maximum_relative_step <= 0.35f &&
               active_pose_maximum_relative_error <= 2.30f,
           "宽高形变继续活动但共同边已不支持旧 X 趋势时，OLS 不得继续"
           "推动基础点，贴边帧/最长贴边/相对总变差/最大相对步长/"
           "最大相对误差=" +
               std::to_string(active_pose_boundary_frames) + "/" +
               std::to_string(maximum_active_pose_boundary_run) + "/" +
               std::to_string(active_pose_relative_variation) + "/" +
               std::to_string(active_pose_maximum_relative_step) + "/" +
               std::to_string(active_pose_maximum_relative_error));

    Aim reversal_aim(config);
    float reversal_true_x = 60.0f;
    int reversal_boundary_frames = 0;
    int reversal_boundary_run = 0;
    int maximum_reversal_boundary_run = 0;
    for (int index = 0; index < 150; ++index) {
        if (index > 0 && index < 100) reversal_true_x += 0.80f;
        if (index >= 100) reversal_true_x -= 0.80f;
        const int pose_sample = std::min(index, 99);
        const int phase_index = pose_sample % 34;
        const float pose_phase = phase_index <= 17
            ? -1.0f + static_cast<float>(phase_index) * (2.0f / 17.0f)
            : 1.0f - static_cast<float>(phase_index - 17) *
                (2.0f / 17.0f);
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(
                static_cast<long long>(index) * 4167));
        frame.detections = {body_box(
            reversal_true_x + pose_phase * 3.0f, 175.0f,
            16.0f + pose_phase * 0.5f,
            70.0f + pose_phase * 1.8f)};
        const AimResult result = reversal_aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "水平窄目标立即换向的 visible-inventory 回归必须逐帧保留目标");
        if (!result.has_target || index < 100 || index >= 130) continue;
        const float width = result.target.x2 - result.target.x1;
        const float ratio = width > 0.0f
            ? (result.target.base_aim_x - result.target.x1) / width : -1.0f;
        const bool boundary =
            std::fabs(ratio - 0.25f) <= 0.0001f ||
            std::fabs(ratio - 0.75f) <= 0.0001f;
        if (boundary) {
            ++reversal_boundary_frames;
            ++reversal_boundary_run;
            maximum_reversal_boundary_run = std::max(
                maximum_reversal_boundary_run, reversal_boundary_run);
        } else {
            reversal_boundary_run = 0;
        }
    }
    expect(reversal_boundary_frames <= 4 &&
               maximum_reversal_boundary_run <= 4,
           "旧方向基础点库存已清晰可见且共同边确认反向时，不得等待趋势"
           "候选累计后才释放，换向贴边帧/最长贴边=" +
               std::to_string(reversal_boundary_frames) + "/" +
               std::to_string(maximum_reversal_boundary_run));
}

void test_horizontal_confirmed_release_does_not_snap_hidden_inventory() {
    // 实机 20260825-140403 的 1458～1473、4559～4575 帧均出现公开
    // 基础点在配置内窗边界驻留后突然穿回，单帧边界退出 P95 已增至
    // 18.55% 框宽。这里保留相同的“持续趋势→反向→小幅二次反向”和
    // 宽高姿态形变，只按框宽归一化验收，不引入任何速度分档。
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.acquisition_range_percent = 150.0f;
    config.body_aim_range_percent = 50.0f;
    config.enable_prediction = false;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    float true_x = 80.0f;
    float previous_relative_ratio = 0.0f;
    bool have_previous_ratio = false;
    float maximum_boundary_exit_step_ratio = 0.0f;
    float maximum_boundary_exit_two_frame_ratio = 0.0f;
    std::array<float, 3> recent_relative_ratios{};
    std::size_t recent_ratio_count = 0;
    int boundary_side_crossings = 0;
    float previous_boundary_side = 0.0f;
    std::string release_trace;

    for (int index = 0; index < 150; ++index) {
        if (index > 0 && index < 100) {
            true_x += 0.80f;
        } else if (index >= 100 && index < 120) {
            true_x -= 5.50f;
        } else if (index >= 120) {
            true_x += 0.55f;
        }
        const int phase_index = index % 34;
        const float pose_phase = phase_index <= 17
            ? -1.0f + static_cast<float>(phase_index) * (2.0f / 17.0f)
            : 1.0f - static_cast<float>(phase_index - 17) *
                (2.0f / 17.0f);
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(
                static_cast<long long>(index) * 4167));
        frame.detections = {body_box(
            true_x + pose_phase * 0.21f, 175.0f,
            17.0f + pose_phase * 0.6f,
            70.0f + pose_phase * 1.8f)};
        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "实机同构的 X 二次换向回归必须逐帧保留目标");
        if (!result.has_target || index < 96) continue;

        const float width = result.target.x2 - result.target.x1;
        const float center_x = (result.target.x1 + result.target.x2) * 0.5f;
        const float relative_ratio = width > 0.0f
            ? (result.target.base_aim_x - center_x) / width : 0.0f;
        if (have_previous_ratio &&
            std::fabs(previous_relative_ratio) >= 0.2499f &&
            std::fabs(relative_ratio) < 0.2499f) {
            maximum_boundary_exit_step_ratio = std::max(
                maximum_boundary_exit_step_ratio,
                std::fabs(relative_ratio - previous_relative_ratio));
        }
        recent_relative_ratios[recent_ratio_count % 3] = relative_ratio;
        ++recent_ratio_count;
        if (recent_ratio_count >= 3) {
            const float two_frames_ago =
                recent_relative_ratios[(recent_ratio_count - 3) % 3];
            if (std::fabs(two_frames_ago) >= 0.2499f &&
                std::fabs(relative_ratio) < 0.2499f) {
                maximum_boundary_exit_two_frame_ratio = std::max(
                    maximum_boundary_exit_two_frame_ratio,
                    std::fabs(relative_ratio - two_frames_ago));
            }
        }
        const float boundary_side = relative_ratio >= 0.2499f
            ? 1.0f : relative_ratio <= -0.2499f ? -1.0f : 0.0f;
        if (boundary_side != 0.0f) {
            if (previous_boundary_side != 0.0f &&
                boundary_side != previous_boundary_side) {
                ++boundary_side_crossings;
            }
            previous_boundary_side = boundary_side;
        }
        if (index >= 98 && index <= 136) {
            release_trace += std::to_string(index) + ":" +
                std::to_string(relative_ratio) + ",";
        }
        previous_relative_ratio = relative_ratio;
        have_previous_ratio = true;
    }

    expect(maximum_boundary_exit_step_ratio <= 0.05f &&
               maximum_boundary_exit_two_frame_ratio <= 0.12f &&
               boundary_side_crossings == 0,
           "已有共同边证据触发 X 库存释放时，不得让隐藏状态从一个"
           "公开内窗边界突释，单帧/两帧边界退出量/跨边次数=" +
               std::to_string(maximum_boundary_exit_step_ratio) + "/" +
               std::to_string(maximum_boundary_exit_two_frame_ratio) + "/" +
               std::to_string(boundary_side_crossings) + "，轨迹=" +
               release_trace);
}

void test_horizontal_persistent_innovation_keeps_velocity_and_delay_continuous() {
    struct Trace {
        std::vector<float> normalized_velocity;
        std::vector<float> normalized_delay;
        std::vector<float> normalized_position_error;
        int velocity_collapses = 0;
        int wrong_direction_frames = 0;
        float response_ratio_after_twelve_frames = 0.0f;
        float maximum_delay_step = 0.0f;
    };
    constexpr int kMotionChangeFrame = 70;
    constexpr float kInitialMotionPerFrame = 0.20f;
    // 320 ROI 下 7 px/frame 明确高于旧 2% ROI（6.4 px/frame）断点；
    // 该用例要求同一观察器仍按几何一致性追赶，而不是换游戏后被隐式限速。
    constexpr float kFastMotionPerFrame = 7.00f;
    const auto base =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    const auto run_case = [&](float roi_scale) {
        AimConfig config;
        config.min_confirmed_hits = 1;
        config.deadzone_pixels = 0.0f;
        config.smoothing = 0.475f;
        config.counts_per_pixel_x = 0.425f;
        config.counts_per_pixel_y = 0.40f;
        config.max_counts_per_frame = 14.0f;
        config.acquisition_range_percent = 150.0f;
        config.enable_prediction = false;
        config.enable_delay_compensation = true;
        config.control_delay_ms = 15.0f;
        config.max_delay_compensation_ms = 44.0f;
        config.max_delay_compensation_percent = 15.0f;
        Aim aim(config);
        Trace trace;
        float true_x = 40.0f * roi_scale;
        float previous_velocity = 0.0f;
        float previous_delay = 0.0f;
        bool have_previous = false;

        for (int index = 0; index < 110; ++index) {
            const float motion_per_frame =
                index < kMotionChangeFrame
                ? kInitialMotionPerFrame : kFastMotionPerFrame;
            if (index > 0) {
                true_x += motion_per_frame * roi_scale;
            }
            const int phase_index = index % 34;
            const float pose_phase = phase_index <= 17
                ? -1.0f + static_cast<float>(phase_index) *
                    (2.0f / 17.0f)
                : 1.0f - static_cast<float>(phase_index - 17) *
                    (2.0f / 17.0f);
            AimFrame frame = make_frame(
                static_cast<std::uint64_t>(index + 1),
                base + std::chrono::microseconds(
                    static_cast<long long>(index) * 4167));
            frame.roi_width = static_cast<int>(320.0f * roi_scale);
            frame.roi_height = static_cast<int>(320.0f * roi_scale);
            frame.source_pixels_per_roi_pixel_x = 1.0f / roi_scale;
            frame.source_pixels_per_roi_pixel_y = 1.0f / roi_scale;
            frame.control_center_x = 160.0f * roi_scale;
            frame.control_center_y = 160.0f * roi_scale;
            frame.lock_active = true;
            frame.detections = {body_box(
                true_x + pose_phase * 3.0f * roi_scale,
                175.0f * roi_scale,
                (42.0f + pose_phase * 1.6f) * roi_scale,
                (90.0f + pose_phase * 1.8f) * roi_scale)};
            const AimResult result = aim.process(frame);
            expect(result.status == AimStatus::SUCCESS && result.has_target,
                   "持续归一化创新回归必须逐帧保留确认目标");
            if (!result.has_target) continue;

            const float normalized_velocity =
                result.target.velocity_x / frame.roi_width;
            const float normalized_delay =
                result.target.delay_compensation_x / frame.roi_width;
            trace.normalized_velocity.push_back(normalized_velocity);
            trace.normalized_delay.push_back(normalized_delay);
            if (index >= kMotionChangeFrame) {
                trace.normalized_position_error.push_back(
                    std::fabs(result.target.base_aim_x - true_x) /
                    frame.roi_width);
                if (have_previous && previous_velocity > 0.0f &&
                    result.target.velocity_x >= 0.0f &&
                    result.target.velocity_x < previous_velocity * 0.25f) {
                    ++trace.velocity_collapses;
                }
                if (result.target.velocity_x < 0.0f) {
                    ++trace.wrong_direction_frames;
                }
            }
            if (index == kMotionChangeFrame + 12) {
                const float expected_velocity =
                    kFastMotionPerFrame * roi_scale * 240.0f;
                trace.response_ratio_after_twelve_frames =
                    result.target.velocity_x / expected_velocity;
            }
            if (have_previous) {
                trace.maximum_delay_step = std::max(
                    trace.maximum_delay_step,
                    std::fabs(result.target.delay_compensation_x -
                              previous_delay) / frame.roi_width);
            }
            previous_velocity = result.target.velocity_x;
            previous_delay = result.target.delay_compensation_x;
            have_previous = true;
        }
        return trace;
    };

    const Trace normal = run_case(1.0f);
    const Trace doubled = run_case(2.0f);
    expect(normal.normalized_velocity.size() ==
               doubled.normalized_velocity.size(),
           "320/640 ROI 轨迹必须生成等长归一化速度序列");
    float maximum_scale_velocity_delta = 0.0f;
    float maximum_scale_delay_delta = 0.0f;
    const std::size_t sample_count = std::min(
        normal.normalized_velocity.size(),
        doubled.normalized_velocity.size());
    for (std::size_t index = 0; index < sample_count; ++index) {
        maximum_scale_velocity_delta = std::max(
            maximum_scale_velocity_delta,
            std::fabs(normal.normalized_velocity[index] -
                      doubled.normalized_velocity[index]));
        maximum_scale_delay_delta = std::max(
            maximum_scale_delay_delta,
            std::fabs(normal.normalized_delay[index] -
                      doubled.normalized_delay[index]));
    }
    std::vector<float> sorted_position_errors =
        normal.normalized_position_error;
    std::sort(sorted_position_errors.begin(), sorted_position_errors.end());
    const float position_error_p95 = sorted_position_errors[
        std::min(sorted_position_errors.size() - 1,
                 static_cast<std::size_t>(
                     sorted_position_errors.size() * 0.95f))];
    expect(normal.velocity_collapses == 0 &&
               normal.wrong_direction_frames == 0 &&
               normal.response_ratio_after_twelve_frames >= 0.55f &&
               normal.maximum_delay_step <= 0.021f &&
               position_error_p95 <= 0.05f &&
               maximum_scale_velocity_delta <= 0.0001f &&
               maximum_scale_delay_delta <= 0.0002f,
           "持续同向创新不得触发 vx 硬清零，且 320/640 ROI 必须比例同构，"
           "塌缩/错向/12帧响应/延迟单步/位置P95/速度缩放差/延迟缩放差=" +
               std::to_string(normal.velocity_collapses) + "/" +
               std::to_string(normal.wrong_direction_frames) + "/" +
               std::to_string(normal.response_ratio_after_twelve_frames) +
               "/" + std::to_string(normal.maximum_delay_step) + "/" +
               std::to_string(position_error_p95) + "/" +
               std::to_string(maximum_scale_velocity_delta) + "/" +
               std::to_string(maximum_scale_delay_delta));
}

void test_horizontal_maneuver_accepts_coherent_second_reversal() {
    constexpr int kFirstManeuverFrame = 70;
    constexpr int kSecondManeuverFrame = 77;
    constexpr float kFastMotionPerFrame = 7.0f;
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.acquisition_range_percent = 150.0f;
    config.enable_prediction = false;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    Aim aim(config);
    const auto base =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    float true_x = 200.0f;
    int first_negative_velocity_frame = -1;
    int late_wrong_direction_frames = 0;
    std::vector<float> recovered_position_errors;
    std::string reversal_trace;

    for (int index = 0; index < 100; ++index) {
        const float motion_per_frame = index < kFirstManeuverFrame
            ? 0.20f
            : index < kSecondManeuverFrame
                ? kFastMotionPerFrame : -kFastMotionPerFrame;
        if (index > 0) true_x += motion_per_frame;
        const int phase_index = index % 34;
        const float pose_phase = phase_index <= 17
            ? -1.0f + static_cast<float>(phase_index) * (2.0f / 17.0f)
            : 1.0f - static_cast<float>(phase_index - 17) *
                (2.0f / 17.0f);
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(
                static_cast<long long>(index) * 4167));
        frame.detections = {body_box(
            true_x + pose_phase * 3.0f, 175.0f,
            42.0f + pose_phase * 1.6f,
            90.0f + pose_phase * 1.8f)};
        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "共同边二次换向回归必须逐帧保留确认目标");
        if (!result.has_target || index < kSecondManeuverFrame) continue;

        if (index <= kSecondManeuverFrame + 12) {
            reversal_trace += std::to_string(index) + ":" +
                std::to_string(result.target.velocity_x) + ",";
        }

        if (first_negative_velocity_frame < 0 &&
            result.target.velocity_x < 0.0f) {
            first_negative_velocity_frame = index;
        }
        if (index >= kSecondManeuverFrame + 8 &&
            result.target.velocity_x > 0.0f) {
            ++late_wrong_direction_frames;
        }
        if (index >= kSecondManeuverFrame + 12) {
            recovered_position_errors.push_back(std::fabs(
                result.target.base_aim_x - true_x));
        }
    }

    std::sort(recovered_position_errors.begin(),
              recovered_position_errors.end());
    const float recovered_error_p95 = recovered_position_errors[
        std::min(recovered_position_errors.size() - 1,
                 static_cast<std::size_t>(
                     recovered_position_errors.size() * 0.95f))];
    expect(first_negative_velocity_frame >= kSecondManeuverFrame &&
               first_negative_velocity_frame <= kSecondManeuverFrame + 4 &&
               late_wrong_direction_frames == 0 &&
               recovered_error_p95 <= 14.0f,
           "确认后的十帧快通道必须按共同边一致性接受二次真实换向，"
           "首次负速度帧/迟到错向帧/恢复位置P95=" +
               std::to_string(first_negative_velocity_frame) + "/" +
               std::to_string(late_wrong_direction_frames) + "/" +
               std::to_string(recovered_error_p95) + "，轨迹=" +
               reversal_trace);
}

void test_current_horizontal_observation_updates_position_during_maneuver() {
    // 真实窗口中，共同边单步跃迁会同时触发趋势抗噪与当前身份框更新。
    // 趋势可以隔离该样本，但当前框必须向本帧观测收敛，不能被历史趋势
    // 留在旧位置或推过当前观测。通过公开 Aim 输入冷启，不注入 Track 状态。
    const auto run_window = [](const auto& observations,
                               std::uint64_t event_sequence,
                               float roi_scale) {
        AimConfig config;
        config.person_class_ids = {0, 2};
        config.head_class_ids = {1, 3};
        config.smoothing = 0.475f;
        config.counts_per_pixel_x = 0.425f;
        config.counts_per_pixel_y = 0.400f;
        config.max_counts_per_frame = 14.0f;
        config.enable_delay_compensation = true;
        config.control_delay_ms = 15.0f;
        config.max_delay_compensation_ms = 44.0f;
        Aim aim(config);
        const auto as_time = [](std::int64_t ns) {
            return std::chrono::steady_clock::time_point(
                std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                    std::chrono::nanoseconds(ns)));
        };
        const auto scaled = [roi_scale](Detection detection) {
            detection.x1 *= roi_scale;
            detection.x2 *= roi_scale;
            detection.y1 *= roi_scale;
            detection.y2 *= roi_scale;
            return detection;
        };
        AimResult previous;
        std::int64_t previous_ns = 0;
        std::uint64_t track_id = 0;
        int checked_frames = 0;
        for (const auto& observation : observations) {
            AimFrame frame = make_frame(
                observation.sequence, as_time(observation.observation_ns));
            frame.control_at = as_time(observation.control_ns);
            frame.roi_width = static_cast<int>(320.0f * roi_scale);
            frame.roi_height = frame.roi_width;
            frame.control_center_x = 160.0f * roi_scale;
            frame.control_center_y = 160.0f * roi_scale;
            frame.lock_active = true;
            frame.detections = {scaled(observation.body)};
            if (observation.has_head) {
                frame.detections.push_back(scaled(observation.head));
            }
            const AimResult result = aim.process(frame);
            expect(result.status == AimStatus::SUCCESS,
                   "真实 X 观测窗口必须逐帧处理成功");
            if (result.has_command) {
                // 测试仅检查观测到 Track 的责任，不伪造设备或相机响应。
                expect(aim.record_backend_completed_command(
                           frame.sequence, frame.control_at, 0, 0),
                       "离线请求的零完成必须可记录");
            }
            if (result.has_target) {
                if (track_id == 0) track_id = result.target.track_id;
                expect(result.target.track_id == track_id &&
                           !result.target.predicted,
                       "真实完整检测窗口不得换目标或退为预测框");
                expect_current_horizontal_base(result, "当前观测位置回归");
            }
            if (observation.sequence >= event_sequence) {
                expect(previous.has_target && result.has_target,
                       "真实共同边跃迁及其后继帧必须保留目标");
                if (previous.has_target && result.has_target) {
                    const float dt = static_cast<float>(
                        observation.observation_ns - previous_ns) * 1e-9f;
                    const float predicted_center = previous.target.base_aim_x +
                        previous.target.velocity_x * dt;
                    const float measured_center =
                        (frame.detections.front().x1 +
                         frame.detections.front().x2) * 0.5f;
                    const float current_center = result.target.base_aim_x;
                    const float tolerance = 0.0001f * roi_scale;
                    expect(current_center >=
                               std::min(predicted_center, measured_center) -
                                   tolerance &&
                               current_center <=
                               std::max(predicted_center, measured_center) +
                                   tolerance &&
                               std::fabs(current_center - measured_center) <=
                               std::fabs(predicted_center - measured_center) *
                                   0.5f + tolerance,
                           "高置信当前框须关闭至少一半位置误差且不越过观测；"
                           "sequence/ROI/预测/观测/base=" +
                               std::to_string(observation.sequence) + "/" +
                               std::to_string(frame.roi_width) + "/" +
                               std::to_string(predicted_center) + "/" +
                               std::to_string(measured_center) + "/" +
                               std::to_string(current_center));
                    ++checked_frames;
                }
            }
            previous = result;
            previous_ns = observation.observation_ns;
        }
        expect(checked_frames == 2,
               "每个真实冷启窗口必须检查事件及其后继帧");
    };
    for (float scale : {1.0f, 2.0f}) {
        run_window(aim_x_current_observation_fixture::kLeftLag, 935, scale);
        run_window(aim_x_current_observation_fixture::kRightOvershoot, 2354, scale);
    }
}

void test_horizontal_maneuver_outliers_preserve_velocity() {
    struct EventCase {
        int start_frame = 0;
        int frame_count = 0;
        const char* boundary = "";
    };
    struct Metrics {
        float maximum_position_delta_ratio = 0.0f;
        float maximum_velocity_delta_ratio_per_second = 0.0f;
        float maximum_delay_delta_ratio = 0.0f;
        float settled_velocity_delta_ratio_per_second = 0.0f;
        float settled_delay_delta_ratio = 0.0f;
        int identity_changes = 0;
        std::string maximum_position_context;
        std::string maximum_velocity_context;
    };
    // 70 帧起由 0.0625% ROI/frame 切为 2.1875% ROI/frame，并叠加与生产
    // 姿态回归相同的中心/宽高三角波，确保实际进入 horizontal maneuver。
    // 异常幅度、框几何和运动量都只用 ROI 比例表达。
    constexpr int kFastMotionStartFrame = 70;
    constexpr int kManeuverWindowFirstFrame = 75;
    constexpr int kManeuverWindowLastFrame = 81;
    constexpr float kSlowMotionRatioPerFrame = 0.000625f;
    constexpr float kFastMotionRatioPerFrame = 0.021875f;
    constexpr float kOutlierOffsetRatio = 0.025f;
    constexpr std::array<EventCase, 4> kEvents{{
        {kManeuverWindowFirstFrame + 1, 1, "首端单帧"},
        {kManeuverWindowFirstFrame + 1, 2, "首端双帧"},
        {kManeuverWindowLastFrame, 1, "末端单帧"},
        {kManeuverWindowLastFrame - 1, 2, "末端双帧"}}};
    const auto base =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);

    const auto run_case = [&](float roi_scale,
                              const EventCase& event,
                              float outlier_side) {
        AimConfig config;
        config.min_confirmed_hits = 1;
        config.deadzone_pixels = 0.0f;
        config.acquisition_range_percent = 150.0f;
        config.enable_prediction = false;
        config.enable_delay_compensation = true;
        config.control_delay_ms = 15.0f;
        config.max_delay_compensation_ms = 44.0f;
        config.max_delay_compensation_percent = 15.0f;
        Aim aim(config);
        Aim reference_aim(config);
        Metrics metrics;
        const float roi_width = 320.0f * roi_scale;
        float true_x = roi_width * 0.125f;
        std::uint64_t track_id = 0;

        for (int index = 0; index < 96; ++index) {
            const float motion_ratio = index < kFastMotionStartFrame
                ? kSlowMotionRatioPerFrame : kFastMotionRatioPerFrame;
            if (index > 0) true_x += motion_ratio * roi_width;
            const bool event_active =
                index >= event.start_frame &&
                index < event.start_frame + event.frame_count;
            const int pose_phase_index = index % 34;
            const float pose_phase = pose_phase_index <= 17
                ? -1.0f + static_cast<float>(pose_phase_index) *
                    (2.0f / 17.0f)
                : 1.0f - static_cast<float>(pose_phase_index - 17) *
                    (2.0f / 17.0f);
            const float pose_center_x =
                pose_phase * 0.009375f * roi_width;
            const float observed_x = true_x + pose_center_x +
                (event_active
                     ? outlier_side * kOutlierOffsetRatio * roi_width
                     : 0.0f);
            const float observed_width =
                (0.13125f + pose_phase * 0.005f) * roi_width;
            const float observed_height =
                (0.28125f + pose_phase * 0.005625f) * roi_width;
            AimFrame frame = make_frame(
                static_cast<std::uint64_t>(index + 1),
                base + std::chrono::microseconds(
                    static_cast<long long>(index) * 4167));
            frame.roi_width = static_cast<int>(roi_width);
            frame.roi_height = static_cast<int>(roi_width);
            frame.control_center_x = roi_width * 0.5f;
            frame.control_center_y = roi_width * 0.5f;
            frame.detections = {body_box(
                observed_x, roi_width * 0.55f,
                observed_width, observed_height)};
            AimFrame reference_frame = frame;
            reference_frame.detections = {body_box(
                true_x + pose_center_x, roi_width * 0.55f,
                observed_width, observed_height)};
            const AimResult result = aim.process(frame);
            const AimResult reference_result =
                reference_aim.process(reference_frame);
            expect(result.status == AimStatus::SUCCESS && result.has_target &&
                       reference_result.status == AimStatus::SUCCESS &&
                       reference_result.has_target,
                   "maneuver 窗内共同边短异常及固定框对照必须逐帧保留目标");
            expect_current_horizontal_base(result, "maneuver 短异常回归");
            expect_current_horizontal_base(
                reference_result, "maneuver 固定框对照");
            if (!result.has_target || !reference_result.has_target) continue;
            if (track_id == 0) track_id = result.target.track_id;
            if (result.target.track_id != track_id) ++metrics.identity_changes;

            if (index < event.start_frame - 1 ||
                index > event.start_frame + event.frame_count + 8) {
                continue;
            }
            const float position_delta_ratio = std::fabs(
                result.target.base_aim_x -
                reference_result.target.base_aim_x) / roi_width;
            const float velocity_delta_ratio_per_second = std::fabs(
                result.target.velocity_x -
                reference_result.target.velocity_x) / roi_width;
            const float delay_delta_ratio = std::fabs(
                result.target.delay_compensation_x -
                reference_result.target.delay_compensation_x) / roi_width;
            if (position_delta_ratio >
                metrics.maximum_position_delta_ratio) {
                metrics.maximum_position_delta_ratio =
                    position_delta_ratio;
                metrics.maximum_position_context =
                    "frame=" + std::to_string(index) +
                    ",base=" + std::to_string(result.target.base_aim_x) +
                    ",ref_base=" +
                    std::to_string(reference_result.target.base_aim_x) +
                    ",box_center=" + std::to_string(
                        (result.target.x1 + result.target.x2) * 0.5f) +
                    ",ref_box_center=" + std::to_string(
                        (reference_result.target.x1 +
                         reference_result.target.x2) * 0.5f);
            }
            if (velocity_delta_ratio_per_second >
                metrics.maximum_velocity_delta_ratio_per_second) {
                metrics.maximum_velocity_delta_ratio_per_second =
                    velocity_delta_ratio_per_second;
                metrics.maximum_velocity_context =
                    "frame=" + std::to_string(index) +
                    ",event=" + event.boundary +
                    ",count=" + std::to_string(event.frame_count) +
                    ",side=" + std::to_string(outlier_side) +
                    ",vx=" + std::to_string(result.target.velocity_x) +
                    ",ref_vx=" +
                    std::to_string(reference_result.target.velocity_x) +
                    ",delay=" +
                    std::to_string(result.target.delay_compensation_x) +
                    ",ref_delay=" + std::to_string(
                        reference_result.target.delay_compensation_x);
            }
            metrics.maximum_delay_delta_ratio = std::max(
                metrics.maximum_delay_delta_ratio, delay_delta_ratio);
            if (index == event.start_frame + event.frame_count + 8) {
                metrics.settled_velocity_delta_ratio_per_second =
                    velocity_delta_ratio_per_second;
                metrics.settled_delay_delta_ratio = delay_delta_ratio;
            }
        }
        return metrics;
    };

    for (const EventCase& event : kEvents) {
        for (const float outlier_side : {-1.0f, 1.0f}) {
            const Metrics normal = run_case(1.0f, event, outlier_side);
            const Metrics doubled = run_case(2.0f, event, outlier_side);
            const float scale_velocity_delta = std::fabs(
                normal.maximum_velocity_delta_ratio_per_second -
                doubled.maximum_velocity_delta_ratio_per_second);
            const float scale_delay_delta = std::fabs(
                normal.maximum_delay_delta_ratio -
                doubled.maximum_delay_delta_ratio);
            expect(
                normal.identity_changes == 0 &&
                    doubled.identity_changes == 0 &&
                    normal.maximum_velocity_delta_ratio_per_second <= 0.25f &&
                    normal.maximum_delay_delta_ratio <= 0.006f &&
                    normal.settled_velocity_delta_ratio_per_second <= 0.10f &&
                    normal.settled_delay_delta_ratio <= 0.003f &&
                    doubled.maximum_velocity_delta_ratio_per_second <= 0.25f &&
                    doubled.maximum_delay_delta_ratio <= 0.006f &&
                    doubled.settled_velocity_delta_ratio_per_second <= 0.10f &&
                    doubled.settled_delay_delta_ratio <= 0.003f &&
                    scale_velocity_delta <= 0.002f &&
                    scale_delay_delta <= 0.0002f,
                "已确认 maneuver 的首末边界内，单/双帧两边共同中心异常"
                "不得重播种 vx 或制造延迟脉冲；当前 base 显式跟随 Track，"
                "不再以隐藏物理锚位置差作合同，且 320/640 ROI 必须比例同构；"
                "边界/帧数/side/320位置/速度/延迟/收敛速度/收敛延迟/"
                "640位置/速度/延迟/收敛速度/收敛延迟/缩放差=" +
                    std::string(event.boundary) + "/" +
                    std::to_string(event.frame_count) + "/" +
                    std::to_string(outlier_side) + "/" +
                    std::to_string(normal.maximum_position_delta_ratio) + "/" +
                    std::to_string(
                        normal.maximum_velocity_delta_ratio_per_second) + "/" +
                    std::to_string(normal.maximum_delay_delta_ratio) + "/" +
                    std::to_string(
                        normal.settled_velocity_delta_ratio_per_second) + "/" +
                    std::to_string(normal.settled_delay_delta_ratio) + "/" +
                    std::to_string(doubled.maximum_position_delta_ratio) + "/" +
                    std::to_string(
                        doubled.maximum_velocity_delta_ratio_per_second) + "/" +
                    std::to_string(doubled.maximum_delay_delta_ratio) + "/" +
                    std::to_string(
                        doubled.settled_velocity_delta_ratio_per_second) + "/" +
                    std::to_string(doubled.settled_delay_delta_ratio) + "/" +
                    std::to_string(scale_velocity_delta) + "/" +
                    std::to_string(scale_delay_delta) +
                    "，320最坏位置=" + normal.maximum_position_context +
                    "，320最坏速度=" + normal.maximum_velocity_context +
                    "，640最坏位置=" + doubled.maximum_position_context +
                    "，640最坏速度=" + doubled.maximum_velocity_context);
        }
    }
}

void test_horizontal_pose_trend_recovers_after_body_semantic_loss() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.max_lost_frames = 3;
    config.deadzone_pixels = 0.0f;
    config.acquisition_range_percent = 150.0f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    std::uint64_t track_id = 0;
    float maximum_recovery_error = 0.0f;
    int recovery_boundary_frames = 0;

    for (int index = 0; index < 180; ++index) {
        const float true_x = 40.0f + static_cast<float>(index) * 0.80f;
        const int phase_index = index % 34;
        const float pose_phase = phase_index <= 17
            ? -1.0f + static_cast<float>(phase_index) * (2.0f / 17.0f)
            : 1.0f - static_cast<float>(phase_index - 17) *
                (2.0f / 17.0f);
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(
                static_cast<long long>(index) * 4167));
        const bool empty_frame = index == 70;
        const bool head_only_frame = index >= 100 && index < 103;
        if (head_only_frame) {
            frame.detections = {head(true_x, 145.0f)};
        } else if (!empty_frame) {
            frame.detections = {body_box(
                true_x + pose_phase * 3.0f, 175.0f,
                42.0f + pose_phase * 1.6f,
                90.0f + pose_phase * 1.8f)};
        }

        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "身体丢失/语义切换期间必须保留原确认轨迹");
        if (!result.has_target) continue;
        if (track_id == 0) track_id = result.target.track_id;
        expect(result.target.track_id == track_id,
               "空帧、head-only 与身体恢复不得更换轨迹身份");

        const bool recovery_body_frame =
            (!empty_frame && !head_only_frame) &&
            ((index >= 71 && index < 100) || index >= 103);
        if (!recovery_body_frame) continue;
        maximum_recovery_error = std::max(
            maximum_recovery_error,
            std::fabs(result.target.base_aim_x - true_x));
        const float width = result.target.x2 - result.target.x1;
        const float ratio = width > 0.0f
            ? (result.target.base_aim_x - result.target.x1) / width : -1.0f;
        if (std::fabs(ratio - 0.25f) <= 0.0001f ||
            std::fabs(ratio - 0.75f) <= 0.0001f) {
            ++recovery_boundary_frames;
        }
    }

    expect(maximum_recovery_error <= 4.0f && recovery_boundary_frames == 0,
           "身体趋势重置后必须用增长窗及时重暖机，最大误差/贴边帧=" +
               std::to_string(maximum_recovery_error) + "/" +
               std::to_string(recovery_boundary_frames));
}

void test_sparse_center_outliers_preserve_velocity_and_current_base() {
    struct OutlierPattern {
        std::array<float, 3> offsets;
        int half_width_frames;
        float half_height_offset;
    };
    constexpr std::array<OutlierPattern, 11> kPatterns{
        {{{{8.0f, 0.0f, 0.0f}}, 0, 0.0f},
         {{{8.0f, 8.0f, 0.0f}}, 0, 0.0f},
         {{{-8.0f, -8.0f, 0.0f}}, 0, 0.0f},
         {{{8.0f, -8.0f, 0.0f}}, 0, 0.0f},
         {{{8.0f, 0.0f, 8.0f}}, 0, 0.0f},
         // 左右单侧裁切各覆盖一帧和两帧；偏移等于丢失半宽的一半。
         {{{6.4f, 0.0f, 0.0f}}, 1, 0.0f},
         {{{6.4f, 6.4f, 0.0f}}, 2, 0.0f},
         {{{-6.4f, 0.0f, 0.0f}}, 1, 0.0f},
         {{{-6.4f, -6.4f, 0.0f}}, 2, 0.0f},
         // 上/下半身只改变 Y 几何，不得触发 X 的单侧截断保护。
         {{{0.0f, 0.0f, 0.0f}}, 0, -17.5f},
         {{{0.0f, 0.0f, 0.0f}}, 0, 17.5f}}};
    constexpr std::array<int, 2> kOutlierStartFrames{20, 90};
    const auto base =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    std::vector<float> position_errors;
    std::vector<float> velocity_errors;
    std::vector<float> second_differences;
    int delayed_boundary_frames = 0;
    int partial_box_edge_frames = 0;
    float maximum_outlier_position_error = 0.0f;
    float maximum_outlier_velocity_error = 0.0f;
    float maximum_warmup_position_delta = 0.0f;
    float maximum_warmup_velocity_delta = 0.0f;
    float maximum_event_position_delta = 0.0f;
    float maximum_event_velocity_delta = 0.0f;
    std::string maximum_event_velocity_context;
    float maximum_event_second_difference = 0.0f;
    float maximum_vertical_position_delta = 0.0f;
    float maximum_vertical_velocity_delta = 0.0f;
    float maximum_vertical_second_difference_delta = 0.0f;

    for (int phase_offset = 0; phase_offset < 34; ++phase_offset) {
        for (const OutlierPattern& pattern : kPatterns) {
            for (const int outlier_start : kOutlierStartFrames) {
                AimConfig config;
                config.min_confirmed_hits = 1;
                config.deadzone_pixels = 0.0f;
                config.acquisition_range_percent = 150.0f;
                Aim aim(config);
                Aim reference_aim(config);
                std::vector<float> scenario_base_points;
                std::vector<float> all_base_points;
                std::vector<float> all_reference_base_points;
                std::uint64_t track_id = 0;

                for (int index = 0; index < 150; ++index) {
                    const float true_x =
                        70.0f + static_cast<float>(index) * 0.20f;
                    const int phase_index = (index + phase_offset) % 34;
                    const float pose_phase =
                        phase_index <= 17
                            ? -1.0f + static_cast<float>(phase_index) *
                                          (2.0f / 17.0f)
                            : 1.0f - static_cast<float>(phase_index - 17) *
                                         (2.0f / 17.0f);
                    const float sparse_outlier =
                        index >= outlier_start && index <= outlier_start + 2
                            ? pattern.offsets[static_cast<std::size_t>(
                                  index - outlier_start)]
                            : 0.0f;
                    const bool outlier_window =
                        index >= outlier_start && index <= outlier_start + 2;
                    const bool horizontal_partial_frame =
                        pattern.half_width_frames > 0 &&
                        index >= outlier_start &&
                        index < outlier_start + pattern.half_width_frames;
                    const bool vertical_partial_frame =
                        outlier_window && pattern.half_height_offset != 0.0f;
                    const bool vertical_comparison_window =
                        pattern.half_height_offset != 0.0f &&
                        index >= outlier_start - 2 &&
                        index <= outlier_start + 12;
                    const float normal_width = 25.6f + pose_phase * 0.8f;
                    const float observed_width =
                        horizontal_partial_frame ? 12.8f : normal_width;
                    const float observed_height =
                        vertical_partial_frame ? 35.0f
                                               : 70.0f + pose_phase * 1.8f;
                    const float observed_center_y =
                        vertical_partial_frame
                            ? 175.0f + pattern.half_height_offset
                            : 175.0f;
                    AimFrame frame = make_frame(
                        static_cast<std::uint64_t>(index + 1),
                        base + std::chrono::microseconds(
                                   static_cast<long long>(index) * 4167));
                    frame.detections = {
                        body_box(true_x + pose_phase * 3.0f + sparse_outlier,
                                 observed_center_y,
                                 observed_width,
                                 observed_height)};
                    AimFrame reference_frame = frame;
                    reference_frame.detections = {
                        body_box(true_x + pose_phase * 3.0f,
                                 175.0f,
                                 normal_width,
                                 70.0f + pose_phase * 1.8f)};
                    const AimResult result = aim.process(frame);
                    const AimResult reference_result =
                        reference_aim.process(reference_frame);
                    expect(result.status == AimStatus::SUCCESS &&
                               result.has_target &&
                               reference_result.status == AimStatus::SUCCESS &&
                               reference_result.has_target,
                           "各姿态相位的稀疏框中心异常必须保留确认轨迹");
                    if (horizontal_partial_frame) {
                        // 夹具的宽形变幅度为 +/- .8，单帧中心步长为
                        // .20 + 6/17；允许这段原输入的不确定性，安全窗仍精确检查。
                        const float input_uncertainty = 0.8f + 0.20f + 6.0f / 17.0f;
                        expect_visible_body_reference(
                            result, frame.detections.front(),
                            true_x + pose_phase * 3.0f,
                            config.body_aim_range_percent, input_uncertainty,
                            "稀疏水平裁切回归");
                    } else {
                        expect_current_horizontal_base(
                            result, "稀疏整框/纵向裁切及恢复回归");
                    }
                    expect_current_horizontal_base(
                        reference_result, "稀疏框中心固定对照");
                    if (!result.has_target || !reference_result.has_target) {
                        continue;
                    }
                    if (track_id == 0) track_id = result.target.track_id;
                    expect(result.target.track_id == track_id,
                           "稀疏框中心异常不得切换轨迹身份");
                    const float position_error =
                        std::fabs(result.target.base_aim_x - true_x);
                    const float velocity_error =
                        std::fabs(result.target.velocity_x - 48.0f);
                    const float reference_position_delta =
                        std::fabs(result.target.base_aim_x -
                                  reference_result.target.base_aim_x);
                    const float reference_velocity_delta =
                        std::fabs(result.target.velocity_x -
                                  reference_result.target.velocity_x);
                    if (index >= outlier_start - 2 &&
                        index <= outlier_start + 12) {
                        maximum_event_position_delta =
                            std::max(maximum_event_position_delta,
                                     reference_position_delta);
                        if (reference_velocity_delta >
                            maximum_event_velocity_delta) {
                            maximum_event_velocity_delta =
                                reference_velocity_delta;
                            maximum_event_velocity_context =
                                "phase=" + std::to_string(phase_offset) +
                                ",start=" + std::to_string(outlier_start) +
                                ",frame=" + std::to_string(index) +
                                ",offsets=" +
                                std::to_string(pattern.offsets[0]) + "," +
                                std::to_string(pattern.offsets[1]) + "," +
                                std::to_string(pattern.offsets[2]) +
                                ",half=" +
                                std::to_string(pattern.half_width_frames) +
                                ",vx=" +
                                std::to_string(result.target.velocity_x) +
                                ",ref_vx=" + std::to_string(
                                    reference_result.target.velocity_x);
                        }
                    }
                    if (vertical_comparison_window) {
                        maximum_vertical_position_delta =
                            std::max(maximum_vertical_position_delta,
                                     reference_position_delta);
                        maximum_vertical_velocity_delta =
                            std::max(maximum_vertical_velocity_delta,
                                     reference_velocity_delta);
                    }
                    if (index >= outlier_start - 2 &&
                        index <= outlier_start + 12) {
                        if (outlier_start < 70) {
                            maximum_warmup_position_delta =
                                std::max(maximum_warmup_position_delta,
                                         reference_position_delta);
                            maximum_warmup_velocity_delta =
                                std::max(maximum_warmup_velocity_delta,
                                         reference_velocity_delta);
                        } else {
                            maximum_outlier_position_error = std::max(
                                maximum_outlier_position_error, position_error);
                            maximum_outlier_velocity_error = std::max(
                                maximum_outlier_velocity_error, velocity_error);
                        }
                    }
                    if (index >= outlier_start + 3 &&
                        index <= outlier_start + 12) {
                        const float width = result.target.x2 - result.target.x1;
                        const float ratio = width > 0.0f
                                                ? (result.target.base_aim_x -
                                                   result.target.x1) /
                                                      width
                                                : -1.0f;
                        if (ratio <= 0.30f || ratio >= 0.70f) {
                            ++delayed_boundary_frames;
                        }
                    }
                    if (index >= outlier_start && index <= outlier_start + 2) {
                        const float width = result.target.x2 - result.target.x1;
                        const float ratio = width > 0.0f
                                                ? (result.target.base_aim_x -
                                                   result.target.x1) /
                                                      width
                                                : -1.0f;
                        if (ratio <= 0.10f || ratio >= 0.90f) {
                            ++partial_box_edge_frames;
                        }
                    }
                    all_base_points.push_back(result.target.base_aim_x);
                    all_reference_base_points.push_back(
                        reference_result.target.base_aim_x);
                    if (all_base_points.size() >= 3 && index >= outlier_start &&
                        index <= outlier_start + 12) {
                        const std::size_t size = all_base_points.size();
                        const float second_difference =
                            all_base_points[size - 1] -
                            2.0f * all_base_points[size - 2] +
                            all_base_points[size - 3];
                        const float reference_second_difference =
                            all_reference_base_points[size - 1] -
                            2.0f * all_reference_base_points[size - 2] +
                            all_reference_base_points[size - 3];
                        maximum_event_second_difference =
                            std::max(maximum_event_second_difference,
                                     std::fabs(second_difference));
                        if (vertical_comparison_window) {
                            maximum_vertical_second_difference_delta = std::max(
                                maximum_vertical_second_difference_delta,
                                std::fabs(second_difference -
                                          reference_second_difference));
                        }
                    }
                    if (index < 70) continue;
                    position_errors.push_back(position_error);
                    velocity_errors.push_back(velocity_error);
                    scenario_base_points.push_back(result.target.base_aim_x);
                }
                for (std::size_t index = 2; index < scenario_base_points.size();
                     ++index) {
                    second_differences.push_back(
                        std::fabs(scenario_base_points[index] -
                                  2.0f * scenario_base_points[index - 1] +
                                  scenario_base_points[index - 2]));
                }
            }
        }
    }

    std::sort(position_errors.begin(), position_errors.end());
    std::sort(velocity_errors.begin(), velocity_errors.end());
    std::sort(second_differences.begin(), second_differences.end());
    const auto percentile = [](const std::vector<float>& values,
                               float fraction) {
        return values[std::min(
            values.size() - 1,
            static_cast<std::size_t>(values.size() * fraction))];
    };
    const float error_p95 = percentile(position_errors, 0.95f);
    const float velocity_error_p95 = percentile(velocity_errors, 0.95f);
    const float second_p99 = percentile(second_differences, 0.99f);
    expect(velocity_error_p95 <= 12.0f &&
               maximum_outlier_velocity_error <= 24.0f &&
               maximum_warmup_velocity_delta <= 24.0f &&
               maximum_event_velocity_delta <= 24.0f &&
               maximum_vertical_velocity_delta <= 8.0f &&
               delayed_boundary_frames == 0 && partial_box_edge_frames == 0,
           "半身框各姿态相位的单/双帧中心异常不得污染速度与身份；当前 "
           "非部分框 base 跟随 Track，水平裁切点遵守可见安全投影，"
           "位置P95/速度P95/二阶P99/异常邻域最大位置误差/"
           "最大速度误差/增长窗最大位置差/最大速度差/"
           "事件相对对照最大位置差/速度差/最大二阶/"
           "上下半身相对对照最大位置差/速度差/二阶差/"
           "恢复段近内窗/异常段近全框边缘=" +
               std::to_string(error_p95) + "/" +
               std::to_string(velocity_error_p95) + "/" +
               std::to_string(second_p99) + "/" +
               std::to_string(maximum_outlier_position_error) + "/" +
               std::to_string(maximum_outlier_velocity_error) + "/" +
               std::to_string(maximum_warmup_position_delta) + "/" +
               std::to_string(maximum_warmup_velocity_delta) + "/" +
               std::to_string(maximum_event_position_delta) + "/" +
               std::to_string(maximum_event_velocity_delta) + "/" +
               std::to_string(maximum_event_second_difference) + "/" +
               std::to_string(maximum_vertical_position_delta) + "/" +
               std::to_string(maximum_vertical_velocity_delta) + "/" +
               std::to_string(maximum_vertical_second_difference_delta) + "/" +
               std::to_string(delayed_boundary_frames) + "/" +
               std::to_string(partial_box_edge_frames) +
               "，最坏速度事件=" + maximum_event_velocity_context);
}

void test_horizontal_partial_visibility_isolates_small_transients() {
    const auto base =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    for (const float normal_width : {12.0f, 16.0f, 25.6f}) {
        for (const float side : {-1.0f, 1.0f}) {
            for (const int partial_frames : {1, 2}) {
                AimConfig config;
                config.min_confirmed_hits = 1;
                config.deadzone_pixels = 0.0f;
                config.acquisition_range_percent = 150.0f;
                Aim aim(config);
                Aim reference_aim(config);
                std::uint64_t track_id = 0;
                float minimum_event_width = normal_width;
                float recovered_width = 0.0f;
                float maximum_position_delta = 0.0f;
                float maximum_velocity_delta = 0.0f;
                float maximum_second_difference_delta = 0.0f;
                std::vector<float> base_points;
                std::vector<float> reference_base_points;

                for (int index = 0; index < 100; ++index) {
                    const float true_x =
                        70.0f + static_cast<float>(index) * 0.20f;
                    const bool partial =
                        index >= 60 && index < 60 + partial_frames;
                    AimFrame frame = make_frame(
                        static_cast<std::uint64_t>(index + 1),
                        base + std::chrono::microseconds(
                                   static_cast<long long>(index) * 4167));
                    frame.detections = {body_box(
                        true_x + (partial ? side * normal_width * 0.25f : 0.0f),
                        175.0f,
                        partial ? normal_width * 0.5f : normal_width,
                        70.0f)};
                    AimFrame reference_frame = frame;
                    reference_frame.detections = {
                        body_box(true_x, 175.0f, normal_width, 70.0f)};
                    const AimResult result = aim.process(frame);
                    const AimResult reference_result =
                        reference_aim.process(reference_frame);
                    expect(result.status == AimStatus::SUCCESS &&
                               result.has_target &&
                               reference_result.status == AimStatus::SUCCESS &&
                               reference_result.has_target,
                           "小框短时单侧截断及完整框对照必须逐帧保留目标");
                    if (!result.has_target || !reference_result.has_target) {
                        continue;
                    }
                    if (track_id == 0) track_id = result.target.track_id;
                    expect(result.target.track_id == track_id,
                           "小框单/双帧截断不得切换轨迹身份");
                    const float reference_x = partial
                        ? visible_body_reference(
                              result, frame.detections.front(),
                              reference_result.target.base_aim_x,
                              config.body_aim_range_percent)
                        : reference_result.target.base_aim_x;
                    if (partial) {
                        expect_visible_body_reference(
                            result, frame.detections.front(), true_x,
                            config.body_aim_range_percent, 0.25f,
                            "单/双帧当前可见安全投影");
                    } else {
                        expect_current_horizontal_base(
                            result, "单/双帧裁切撤回后的当前锚点");
                    }
                    if (index >= 58 && index <= 70) {
                        maximum_position_delta = std::max(
                            maximum_position_delta,
                            std::fabs(result.target.base_aim_x -
                                      reference_x));
                        maximum_velocity_delta = std::max(
                            maximum_velocity_delta,
                            std::fabs(result.target.velocity_x -
                                      reference_result.target.velocity_x));
                    }
                    if (partial) {
                        minimum_event_width =
                            std::min(minimum_event_width,
                                     result.target.x2 - result.target.x1);
                    }
                    if (index == 70) {
                        recovered_width = result.target.x2 - result.target.x1;
                    }
                    base_points.push_back(result.target.base_aim_x);
                    reference_base_points.push_back(reference_x);
                    if (base_points.size() >= 3 && index >= 58 && index <= 70) {
                        const std::size_t size = base_points.size();
                        const float second_difference =
                            base_points[size - 1] -
                            2.0f * base_points[size - 2] +
                            base_points[size - 3];
                        const float reference_second_difference =
                            reference_base_points[size - 1] -
                            2.0f * reference_base_points[size - 2] +
                            reference_base_points[size - 3];
                        maximum_second_difference_delta =
                            std::max(maximum_second_difference_delta,
                                     std::fabs(second_difference -
                                               reference_second_difference));
                    }
                }

                expect(minimum_event_width >= normal_width * 0.90f &&
                           recovered_width >= normal_width * 0.95f &&
                           maximum_position_delta <= 0.25f &&
                           maximum_velocity_delta <= 2.0f &&
                           maximum_second_difference_delta <= 0.25f,
                       "小目标单/双帧裁切必须保留规范框，并与可见窗投影对照一致，"
                       "原宽/side/帧数/最小宽/恢复宽/最大位置差/速度差/"
                       "二阶差=" +
                           std::to_string(normal_width) + "/" +
                           std::to_string(side) + "/" +
                           std::to_string(partial_frames) + "/" +
                           std::to_string(minimum_event_width) + "/" +
                           std::to_string(recovered_width) + "/" +
                           std::to_string(maximum_position_delta) + "/" +
                           std::to_string(maximum_velocity_delta) + "/" +
                           std::to_string(maximum_second_difference_delta));
            }
        }
    }
}

void test_partial_visibility_exact_three_recovers_track_width() {
    const auto base =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    for (const float normal_width : {12.0f, 16.0f, 25.6f}) {
        for (const float event_confidence : {0.20f, 0.90f}) {
            for (const float side : {-1.0f, 1.0f}) {
                AimConfig config;
                config.min_confirmed_hits = 1;
                config.deadzone_pixels = 0.0f;
                config.acquisition_range_percent = 150.0f;
                Aim aim(config);
                Aim reference_aim(config);
                std::uint64_t track_id = 0;
                float width_after_two = 0.0f;
                float width_at_confirmation = 0.0f;
                float width_after_three_full = 0.0f;
                float ratio_after_three_full = -1.0f;
                float maximum_first_two_position_delta = 0.0f;
                float position_delta_after_three_full = 0.0f;
                float final_position_delta = 0.0f;
                float maximum_transition_second_difference = 0.0f;
                std::vector<float> base_points;

                for (int index = 0; index < 100; ++index) {
                    const float true_x =
                        70.0f + static_cast<float>(index) * 0.20f;
                    const bool partial = index >= 60 && index <= 62;
                    const float confidence =
                        index >= 60 && index <= 70 ? event_confidence : 0.90f;
                    AimFrame frame = make_frame(
                        static_cast<std::uint64_t>(index + 1),
                        base + std::chrono::microseconds(
                                   static_cast<long long>(index) * 4167));
                    frame.detections = {body_box(
                        true_x + (partial ? side * normal_width * 0.25f : 0.0f),
                        175.0f,
                        partial ? normal_width * 0.5f : normal_width,
                        70.0f,
                        confidence)};
                    AimFrame reference_frame = frame;
                    reference_frame.detections = {body_box(
                        true_x, 175.0f, normal_width, 70.0f, confidence)};
                    const AimResult result = aim.process(frame);
                    const AimResult reference_result =
                        reference_aim.process(reference_frame);
                    expect(result.status == AimStatus::SUCCESS &&
                               result.has_target &&
                               reference_result.status == AimStatus::SUCCESS &&
                               reference_result.has_target,
                           "恰好三帧单侧截断及完整框对照必须逐帧保留目标");
                    if (partial) {
                        expect_visible_body_reference(
                            result, frame.detections.front(), true_x,
                            config.body_aim_range_percent, 0.25f,
                            "三帧单侧截断回归");
                    } else {
                        expect_current_horizontal_base(
                            result, "三帧截断前及完整恢复回归");
                    }
                    expect_current_horizontal_base(
                        reference_result, "三帧单侧截断完整框对照");
                    if (!result.has_target || !reference_result.has_target) {
                        continue;
                    }
                    if (track_id == 0) track_id = result.target.track_id;
                    expect(result.target.track_id == track_id,
                           "恰好三帧截断及立即恢复不得切换轨迹身份");
                    const float width = result.target.x2 - result.target.x1;
                    const float ratio =
                        width > 0.0f
                            ? (result.target.base_aim_x - result.target.x1) /
                                  width
                            : -1.0f;
                    const float position_delta =
                        std::fabs(result.target.base_aim_x -
                                  reference_result.target.base_aim_x);
                    if (index >= 60 && index <= 61) {
                        maximum_first_two_position_delta = std::max(
                            maximum_first_two_position_delta, position_delta);
                    }
                    if (index == 61) width_after_two = width;
                    if (index == 62) width_at_confirmation = width;
                    if (index == 65) {
                        width_after_three_full = width;
                        ratio_after_three_full = ratio;
                        position_delta_after_three_full = position_delta;
                    }
                    if (index == 70) final_position_delta = position_delta;
                    base_points.push_back(result.target.base_aim_x);
                    if (base_points.size() >= 3 && index >= 58 && index <= 70) {
                        const std::size_t size = base_points.size();
                        maximum_transition_second_difference =
                            std::max(maximum_transition_second_difference,
                                     std::fabs(base_points[size - 1] -
                                               2.0f * base_points[size - 2] +
                                               base_points[size - 3]));
                    }
                }

                const float confirmation_maximum_width_ratio =
                    event_confidence >= config.high_confidence ? 0.70f : 0.82f;
                expect(
                    width_after_two >= normal_width * 0.90f &&
                        width_at_confirmation <=
                            normal_width * confirmation_maximum_width_ratio &&
                        width_after_three_full >= normal_width * 0.93f &&
                        ratio_after_three_full >= 0.30f &&
                        ratio_after_three_full <= 0.70f,
                    "恰好三帧截断必须确认一次并恢复 Track 宽度；当前 base "
                    "恢复当前 Track 比例点，部分期遵守可见安全投影，"
                    "原宽/置信度/side/第二帧宽/确认宽/恢复宽/恢复ratio/"
                    "前两帧位置差/恢复位置差/末端位置差/最大二阶=" +
                        std::to_string(normal_width) + "/" +
                        std::to_string(event_confidence) + "/" +
                        std::to_string(side) + "/" +
                        std::to_string(width_after_two) + "/" +
                        std::to_string(width_at_confirmation) + "/" +
                        std::to_string(width_after_three_full) + "/" +
                        std::to_string(ratio_after_three_full) + "/" +
                        std::to_string(maximum_first_two_position_delta) + "/" +
                        std::to_string(position_delta_after_three_full) + "/" +
                        std::to_string(final_position_delta) + "/" +
                        std::to_string(maximum_transition_second_difference));
            }
        }
    }
}

void test_horizontal_partial_rebuild_does_not_inject_velocity() {
    const auto base =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    for (const float normal_width : {12.0f, 25.6f}) {
        for (const float motion_per_frame :
                 {-1.70f, -0.20f, 0.0f, 0.20f, 1.70f}) {
            for (const float event_confidence : {0.20f, 0.90f}) {
                for (const float side : {-1.0f, 1.0f}) {
                    AimConfig config;
                    config.min_confirmed_hits = 1;
                    config.deadzone_pixels = 0.0f;
                    config.acquisition_range_percent = 150.0f;
                    Aim aim(config);
                    std::uint64_t track_id = 0;
                    float maximum_wrong_direction_velocity = 0.0f;
                    float maximum_rebuild_velocity_error = 0.0f;
                    float maximum_rebuild_absolute_velocity = 0.0f;
                    float settled_partial_velocity_error = 0.0f;
                    float settled_recovery_velocity_error = 0.0f;
                    const float expected_velocity = motion_per_frame * 240.0f;
                    const bool legacy_low_motion_case =
                        std::fabs(motion_per_frame) <= 0.20f;

                    for (int index = 0; index < 100; ++index) {
                        const float true_x =
                            120.0f +
                            static_cast<float>(index) * motion_per_frame;
                        const bool partial = index >= 60 && index < 75;
                        const float confidence = index >= 60 && index <= 85
                                                     ? event_confidence
                                                     : 0.90f;
                        AimFrame frame = make_frame(
                            static_cast<std::uint64_t>(index + 1),
                            base + std::chrono::microseconds(
                                       static_cast<long long>(index) * 4167));
                        frame.detections = {body_box(
                            true_x +
                                (partial ? side * normal_width * 0.25f : 0.0f),
                            175.0f,
                            partial ? normal_width * 0.5f : normal_width,
                            70.0f,
                            confidence)};
                        const AimResult result = aim.process(frame);
                        expect(result.status == AimStatus::SUCCESS &&
                                   result.has_target,
                               "静止及双向运动的半身重建必须逐帧保留目标");
                        if (!result.has_target) continue;
                        if (track_id == 0) track_id = result.target.track_id;
                        expect(result.target.track_id == track_id,
                               "静止及双向半身重建不得切换轨迹身份");
                        const bool rebuilding_partial =
                            index >= 62 && index <= 64;
                        const bool rebuilding_full = index >= 75 && index <= 78;
                        if (rebuilding_partial || rebuilding_full) {
                            maximum_rebuild_velocity_error = std::max(
                                maximum_rebuild_velocity_error,
                                std::fabs(result.target.velocity_x -
                                          expected_velocity));
                            maximum_rebuild_absolute_velocity = std::max(
                                maximum_rebuild_absolute_velocity,
                                std::fabs(result.target.velocity_x));
                            if (motion_per_frame > 0.0f) {
                                maximum_wrong_direction_velocity =
                                    std::max(maximum_wrong_direction_velocity,
                                             -result.target.velocity_x);
                            } else if (motion_per_frame < 0.0f) {
                                maximum_wrong_direction_velocity =
                                    std::max(maximum_wrong_direction_velocity,
                                             result.target.velocity_x);
                            } else {
                                maximum_wrong_direction_velocity = std::max(
                                    maximum_wrong_direction_velocity,
                                    std::fabs(result.target.velocity_x));
                            }
                        }
                        if (index == 70) {
                            settled_partial_velocity_error = std::fabs(
                                result.target.velocity_x - expected_velocity);
                        }
                        if (index == 85) {
                            settled_recovery_velocity_error = std::fabs(
                                result.target.velocity_x - expected_velocity);
                        }
                    }

                    expect(
                        maximum_wrong_direction_velocity <= 2.0f &&
                            maximum_rebuild_velocity_error <= 60.0f &&
                            (!legacy_low_motion_case ||
                             maximum_rebuild_absolute_velocity <= 60.0f) &&
                            settled_partial_velocity_error <= 15.0f &&
                            settled_recovery_velocity_error <= 15.0f,
                        "半身确认与完整框恢复的五点预热不得注入反向速度，"
                        "原宽/每帧运动/置信度/side/最大错向速度/重建速度误差/"
                        "重建绝对速度/半框稳定误差/完整框稳定误差=" +
                            std::to_string(normal_width) + "/" +
                            std::to_string(motion_per_frame) + "/" +
                            std::to_string(event_confidence) + "/" +
                            std::to_string(side) + "/" +
                            std::to_string(maximum_wrong_direction_velocity) +
                            "/" +
                            std::to_string(maximum_rebuild_velocity_error) +
                            "/" +
                            std::to_string(maximum_rebuild_absolute_velocity) +
                            "/" +
                            std::to_string(settled_partial_velocity_error) +
                            "/" +
                            std::to_string(settled_recovery_velocity_error));
                }
            }
        }
    }
}

void test_head_only_width_change_skips_body_partial_guard() {
    const auto base =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    for (const float side : {-1.0f, 1.0f}) {
        AimConfig config;
        config.min_confirmed_hits = 1;
        config.deadzone_pixels = 0.0f;
        config.acquisition_range_percent = 150.0f;
        Aim aim(config);
        std::uint64_t track_id = 0;
        float first_partial_width = 0.0f;
        float third_partial_width = 0.0f;
        float recovered_width = 0.0f;

        for (int index = 0; index < 80; ++index) {
            const float true_x = 120.0f + static_cast<float>(index) * 0.20f;
            const bool partial = index >= 50 && index <= 52;
            AimFrame frame =
                make_frame(static_cast<std::uint64_t>(index + 1),
                           base + std::chrono::microseconds(
                                      static_cast<long long>(index) * 4167));
            frame.detections = {
                head_box(true_x + (partial ? side * 3.5f : 0.0f),
                         145.0f,
                         partial ? 7.0f : 14.0f,
                         14.0f)};
            const AimResult result = aim.process(frame);
            expect(result.status == AimStatus::SUCCESS && result.has_target,
                   "head-only 宽度变化必须逐帧保留目标");
            if (!result.has_target) continue;
            if (track_id == 0) track_id = result.target.track_id;
            expect(result.target.track_id == track_id,
                   "head-only 宽度变化不得切换轨迹身份");
            const float width = result.target.x2 - result.target.x1;
            if (index == 50) first_partial_width = width;
            if (index == 52) third_partial_width = width;
            if (index == 60) recovered_width = width;
        }

        expect(first_partial_width <= 10.5f && third_partial_width <= 8.0f &&
                   recovered_width >= 13.5f,
               "head-only 必须直接采用自身几何，不能累计 body 半身确认，"
               "side/首帧半框宽/第三帧半框宽/恢复宽=" +
                   std::to_string(side) + "/" +
                   std::to_string(first_partial_width) + "/" +
                   std::to_string(third_partial_width) + "/" +
                   std::to_string(recovered_width));
    }
}

void test_partial_visibility_persistent_geometry_recovers_track_width() {
    const auto base =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    for (const float normal_width : {12.0f, 16.0f, 25.6f}) {
        for (const float side : {-1.0f, 1.0f}) {
            AimConfig config;
            config.min_confirmed_hits = 1;
            config.deadzone_pixels = 0.0f;
            config.acquisition_range_percent = 150.0f;
            Aim aim(config);
            Aim reference_aim(config);
            std::uint64_t track_id = 0;
            float width_before_confirmation = 0.0f;
            float width_at_confirmation = 0.0f;
            float persistent_width = 0.0f;
            float recovered_width = 0.0f;
            float maximum_first_two_position_delta = 0.0f;
            float maximum_first_two_velocity_delta = 0.0f;
            float maximum_recovery_position_delta = 0.0f;
            float final_recovery_position_delta = 0.0f;
            float maximum_transition_second_difference = 0.0f;
            int transition_edge_frames = 0;
            int stable_partial_boundary_frames = 0;
            std::vector<float> stable_canonical_center_errors;
            std::vector<float> stable_velocity_deltas;
            std::vector<float> base_points;

            for (int index = 0; index < 120; ++index) {
                const float true_x = 70.0f + static_cast<float>(index) * 0.20f;
                const bool persistent_partial = index >= 60 && index < 75;
                AimFrame frame = make_frame(
                    static_cast<std::uint64_t>(index + 1),
                    base + std::chrono::microseconds(
                               static_cast<long long>(index) * 4167));
                frame.detections = {body_box(
                    true_x + (persistent_partial ? side * normal_width * 0.25f
                                                 : 0.0f),
                    175.0f,
                    persistent_partial ? normal_width * 0.5f : normal_width,
                    70.0f)};
                AimFrame reference_frame = frame;
                reference_frame.detections = {
                    body_box(true_x, 175.0f, normal_width, 70.0f)};
                const AimResult result = aim.process(frame);
                const AimResult reference_result =
                    reference_aim.process(reference_frame);
                expect(result.status == AimStatus::SUCCESS &&
                           result.has_target &&
                           reference_result.status == AimStatus::SUCCESS &&
                           reference_result.has_target,
                       "持续单侧半身框及完整框对照必须逐帧保留目标");
                if (persistent_partial) {
                    expect_visible_body_reference(
                        result, frame.detections.front(), true_x,
                        config.body_aim_range_percent, 0.25f,
                        "持续单侧半身框回归");
                } else {
                    expect_current_horizontal_base(
                        result, "持续部分框前及完整恢复回归");
                }
                expect_current_horizontal_base(
                    reference_result, "持续单侧半身框完整框对照");
                if (!result.has_target || !reference_result.has_target)
                    continue;
                if (track_id == 0) track_id = result.target.track_id;
                expect(result.target.track_id == track_id,
                       "持续单侧半身框和完整身体恢复不得切换轨迹身份");

                const float tracked_width = result.target.x2 - result.target.x1;
                const float tracked_ratio =
                    tracked_width > 0.0f
                        ? (result.target.base_aim_x - result.target.x1) /
                              tracked_width
                        : -1.0f;
                const float position_delta =
                    std::fabs(result.target.base_aim_x -
                              reference_result.target.base_aim_x);
                const float velocity_delta =
                    std::fabs(result.target.velocity_x -
                              reference_result.target.velocity_x);
                if (index >= 60 && index <= 61) {
                    maximum_first_two_position_delta = std::max(
                        maximum_first_two_position_delta, position_delta);
                    maximum_first_two_velocity_delta = std::max(
                        maximum_first_two_velocity_delta, velocity_delta);
                }
                if (index >= 62 && index <= 65 &&
                    (tracked_ratio <= 0.05f || tracked_ratio >= 0.95f)) {
                    ++transition_edge_frames;
                }
                if (index >= 70 && index < 75) {
                    if (tracked_ratio <= 0.25f || tracked_ratio >= 0.75f) {
                        ++stable_partial_boundary_frames;
                    }
                    // 单侧裁切后的可见框中心不是人物物理中心。基础点应
                    // 继续贴合完整框对照（必要时受公开内窗边界限制），
                    // 而不是追逐裁切中心并在恢复时再反向一次。
                    stable_canonical_center_errors.push_back(
                        std::fabs(result.target.base_aim_x -
                                  reference_result.target.base_aim_x));
                    stable_velocity_deltas.push_back(velocity_delta);
                }
                if (index >= 77 && index <= 84) {
                    maximum_recovery_position_delta = std::max(
                        maximum_recovery_position_delta, position_delta);
                }
                if (index == 84) {
                    final_recovery_position_delta = position_delta;
                }
                if (index == 61) width_before_confirmation = tracked_width;
                if (index == 62) width_at_confirmation = tracked_width;
                if (index == 70) persistent_width = tracked_width;
                if (index == 77) recovered_width = tracked_width;

                base_points.push_back(result.target.base_aim_x);
                if (base_points.size() >= 3 && index >= 58 && index <= 82) {
                    const std::size_t size = base_points.size();
                    maximum_transition_second_difference =
                        std::max(maximum_transition_second_difference,
                                 std::fabs(base_points[size - 1] -
                                           2.0f * base_points[size - 2] +
                                           base_points[size - 3]));
                }
            }

            std::sort(stable_canonical_center_errors.begin(),
                      stable_canonical_center_errors.end());
            std::sort(stable_velocity_deltas.begin(),
                      stable_velocity_deltas.end());
            const auto p95 = [](const std::vector<float>& values) {
                return values[std::min(
                    values.size() - 1,
                    static_cast<std::size_t>(values.size() * 0.95f))];
            };
            const float stable_center_error_p95 =
                p95(stable_canonical_center_errors);
            const float stable_velocity_delta_p95 = p95(stable_velocity_deltas);
            expect(
                width_before_confirmation >= normal_width * 0.90f &&
                    width_at_confirmation <= normal_width * 0.70f &&
                    persistent_width <= normal_width * 0.58f &&
                    recovered_width >= normal_width * 0.93f &&
                    maximum_first_two_velocity_delta <= 2.0f &&
                    transition_edge_frames <= 2 &&
                    stable_partial_boundary_frames <= 5 &&
                    stable_velocity_delta_p95 <= 24.0f,
                "左右持续截断应在第三帧接受并保持身份、宽度与速度连续；"
                "部分期身体参考受可见窗限制，恢复后回到当前 Track 比例点，"
                "原宽/side/确认前宽/第三帧宽/持续宽/恢复宽/"
                "前两帧位置差/速度差/"
                "过渡贴边/稳定贴边/稳定中心误差P95/速度差P95/恢复位置差/"
                "恢复末位置差/最大二阶=" +
                    std::to_string(normal_width) + "/" + std::to_string(side) +
                    "/" + std::to_string(width_before_confirmation) + "/" +
                    std::to_string(width_at_confirmation) + "/" +
                    std::to_string(persistent_width) + "/" +
                    std::to_string(recovered_width) + "/" +
                    std::to_string(maximum_first_two_position_delta) + "/" +
                    std::to_string(maximum_first_two_velocity_delta) + "/" +
                    std::to_string(transition_edge_frames) + "/" +
                    std::to_string(stable_partial_boundary_frames) + "/" +
                    std::to_string(stable_center_error_p95) + "/" +
                    std::to_string(stable_velocity_delta_p95) + "/" +
                    std::to_string(maximum_recovery_position_delta) + "/" +
                    std::to_string(final_recovery_position_delta) + "/" +
                    std::to_string(maximum_transition_second_difference));
        }
    }
}

// 已知完整输入位置是测试真值；不使用生产的 partial/canonical 诊断字段。
// 独立合成来源合同：BG不是051df1c原Run的测量，固定图也不是物理闭环。
void test_synthetic_background_maintenance_releases_to_base() {
    for (bool prediction : {false, true}) {
        for (int direction : {-1, 1}) {
            AimConfig config;
            config.min_confirmed_hits = 1;
            config.enable_delay_compensation = true;
            config.enable_prediction = prediction;
            config.control_delay_ms = 15.0f;
            config.max_delay_compensation_ms = 44.0f;
            config.body_aim_height_ratio = 0.5f;
            config.acquisition_range_percent = 100.0f;
            config.counts_per_pixel_x = 0.425f;
            config.counts_per_pixel_y = 0.4f;
            config.deadzone_pixels = 1.5f;
            config.max_counts_per_frame = 14.0f;
            config.smoothing = 0.475f;
            Aim aim(config);
            const auto start = std::chrono::steady_clock::time_point(std::chrono::seconds(100));
            int opportunities = 0;
            int moving_commands = 0;
            int lead_frames = 0;
            int missing_commands = 0;
            for (int index = 0; index < 480; ++index) {
                AimFrame frame;
                frame.sequence = index + 1;
                frame.captured_at = start + std::chrono::microseconds(index * 4167LL);
                frame.control_at = frame.captured_at + std::chrono::milliseconds(9);
                frame.roi_width = frame.roi_height = 320;
                frame.control_center_x = frame.control_center_y = 160.0f;
                frame.observation_epoch = 17;
                frame.lock_active = true;
                const float x = 160.0f + direction * (index < 320 ? 0.75f : 8.0f);
                frame.detections = {{x - 20.0f, 120.0f, x + 20.0f, 200.0f, 0.9f, 0}};
                if (index > 0) {
                    frame.background_motion_x = {
                        index < 320 ? AimBackgroundMotionStatus::VALID : AimBackgroundMotionStatus::MISSING,
                        frame.sequence - 1, frame.sequence,
                        start + std::chrono::microseconds((index - 1) * 4167LL),
                        frame.captured_at, 17,
                        index < 160 ? -direction * 0.75006f : 0.0f, 0.95f, 0.0f, 4};
                }
                const auto result = aim.process(frame);
                expect(result.status == AimStatus::SUCCESS && result.has_target &&
                           std::isfinite(result.target.aim_x) && std::isfinite(result.target.aim_y) &&
                           std::hypot(static_cast<float>(result.command.dx_counts),
                                      static_cast<float>(result.command.dy_counts)) <= 14.0f &&
                           result.command.dy_counts == 0,
                       "独立合成三阶段必须全帧保持目标、有限、Y零和二维上限");
                if (index >= 80 && index < 160) {
                    expect(std::fabs(result.target.base_aim_x - 160.0f) <= config.deadzone_pixels,
                           "合成维护机会必须位于实际位置deadzone内");
                    if (result.control.background_motion_use_x == AimBackgroundMotionUse::CONSUMED &&
                        direction * result.control.target_motion_maintenance_x_counts > 0.0f) ++opportunities;
                    if (direction * result.command.dx_counts > 0) ++moving_commands;
                    if (direction * result.target.lead_x > 0.0f) ++lead_frames;
                }
                if (index >= 288 && index < 320) {
                    expect(std::fabs(result.target.lead_x) < 0.001f &&
                               std::fabs(result.target.aim_x - result.target.base_aim_x) < 0.001f &&
                               std::fabs(result.control.target_motion_maintenance_x_counts) < 0.001f,
                           "有效零世界必须释放预测及名义维护回基础，不要求尚在纠偏的R清零");
                }
                if (index >= 400) {
                    expect(result.control.background_motion_use_x != AimBackgroundMotionUse::CONSUMED &&
                               std::fabs(result.target.lead_x) < 0.001f &&
                               std::fabs(result.target.aim_x - result.target.base_aim_x) < 0.001f,
                           "缺BG必须撤去独立预测来源并保留当前基础点");
                    if (direction * result.command.dx_counts > 0) ++missing_commands;
                }
                if (result.has_command) {
                    expect(aim.record_backend_completed_command(frame.sequence,
                               frame.control_at + std::chrono::microseconds(100),
                               result.command.dx_counts, result.command.dy_counts),
                           "合成来源合同只确认本分支实际请求");
                }
            }
            expect(opportunities == 80 && moving_commands == 80,
                   "合格DZ维护必须80/80非空同向输出，不能以空状态通过");
            if (prediction) expect(lead_frames == 80, "合法持续来源必须80/80建立非空同向预测");
            expect(missing_commands == 80, "缺源后当前位置仍须80/80非空基础纠偏");
        }
    }
}

void test_current_x_response_inside_deadzone() {
    using namespace aim_x_current_response_replay_fixture;
    AimConfig config;
    config.person_class_ids = {0, 2};
    config.head_class_ids = {1, 3};
    config.high_confidence = 0.25f;
    config.low_confidence = 0.1f;
    config.min_confirmed_hits = 2;
    config.max_lost_frames = 8;
    config.min_iou = 0.1f;
    config.max_center_distance = 0.25f;
    config.switch_margin = 0.2f;
    config.switch_confirm_frames = 3;
    config.switch_cooldown_frames = 5;
    config.acquisition_range_percent = 90.0f;
    config.body_aim_height_ratio = 0.35f;
    config.body_aim_range_percent = 50.0f;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.4f;
    config.max_counts_per_frame = 14.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = false;
    config.max_prediction_lead_percent = 35.0f;
    config.predicted_gain = 0.5f;
    Aim aim(config);
    const auto at = [](std::int64_t ns) {
        return std::chrono::steady_clock::time_point(
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::nanoseconds(ns)));
    };
    std::array<int, 2> sample_counts{};
    std::array<int, 2> response_counts{};
    std::array<int, 2> qualified_maintenance_counts{};
    std::array<std::uint64_t, 2> first_response{};
    for (const auto& sample : kSamples) {
        if (sample.clock_reset) aim.reset();
        AimFrame frame;
        frame.sequence = sample.sequence;
        frame.captured_at = at(sample.observation_ns);
        frame.control_at = at(sample.control_ns);
        frame.roi_width = 320;
        frame.roi_height = 320;
        frame.control_center_x = 160.0f;
        frame.control_center_y = 160.0f;
        frame.source_pixels_per_roi_pixel_x = 1.0f;
        frame.source_pixels_per_roi_pixel_y = 1.0f;
        frame.lock_active = sample.lock_active;
        for (int index = 0; index < sample.detection_count; ++index) {
            frame.detections.push_back(sample.detections[static_cast<std::size_t>(index)]);
        }
        const auto result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS,
               "当前真实响应前缀必须正常处理每个公开输入");
        if (result.has_command) {
            // 原完成 offset 只提供软件反馈时间；变更后的 counts 并非原设备回执。
            expect(aim.record_backend_completed_command(
                       frame.sequence, at(sample.control_ns + sample.backend_offset_ns),
                       frame.lock_active ? result.command.dx_counts : 0,
                       frame.lock_active ? result.command.dy_counts : 0),
                   "当前响应回归必须成功确认本分支自身请求");
        }
        record_historical_y(sample.sequence, result.command.dy_counts, sample.expected_dy, "当前响应前缀原Y请求");
        expect((!result.has_target || result.command.dx_counts *
                       (result.target.base_aim_x - 160.0f) >= 0.0f) &&
                   std::hypot(static_cast<float>(result.command.dx_counts),
                              static_cast<float>(result.command.dy_counts)) <= 14.0f,
               "当前 X 响应修复必须保留整个真实前缀的 Y、当前方向与二维上限");
        for (std::size_t index = 0; index < 2; ++index) {
            const std::uint64_t first = index == 0 ? 1569 : 1907;
            const std::uint64_t last = index == 0 ? 1576 : 1914;
            const int direction = index == 0 ? 1 : -1;
            if (sample.sequence < first || sample.sequence > last) continue;
            ++sample_counts[index];
            const float error = direction * (result.target.base_aim_x - 160.0f);
            expect(result.has_target && error > 0.0f && error <= config.deadzone_pixels,
                   "真实响应窗口必须保持已同新向的 deadzone 内位置前提");
            if (direction * result.control.modelled_response_x_counts > 0.0f &&
                direction * result.control.shaped_x_counts > 0.0f) {
                ++qualified_maintenance_counts[index];
            }
            if (direction * result.command.dx_counts > 0) {
                ++response_counts[index];
                if (first_response[index] == 0) first_response[index] = sample.sequence;
            }
        }
    }
    for (std::size_t index = 0; index < 2; ++index) {
        expect(sample_counts[index] == 8 &&
                   (qualified_maintenance_counts[index] == 0 || response_counts[index] > 0),
               "原八帧窗口若存在当前获准同向维护必须非空响应；没有P/M资格不能强迫整数，窗口=" +
                   std::to_string(index));
    }
    // 旧Run窗口可能无获准维护，另以独立合成输入证明该能力非空。
    test_synthetic_background_maintenance_releases_to_base();
    std::cout << "051df1c 实际 X 响应回归：软件首请求=" << first_response[0]
              << "/" << first_response[1] << "，不代表物理验收\n";
}


void test_current_opposed_edges_preserve_x_motion_request() {
    using namespace aim_x_opposed_edge_replay_fixture;
    AimConfig config;
    config.person_class_ids = {0, 2};
    config.head_class_ids = {1, 3};
    config.high_confidence = 0.25f;
    config.low_confidence = 0.1f;
    config.min_confirmed_hits = 2;
    config.max_lost_frames = 8;
    config.min_iou = 0.1f;
    config.max_center_distance = 0.25f;
    config.switch_margin = 0.2f;
    config.switch_confirm_frames = 3;
    config.switch_cooldown_frames = 5;
    config.acquisition_range_percent = 90.0f;
    config.body_aim_height_ratio = 0.35f;
    config.body_aim_range_percent = 50.0f;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.4f;
    config.max_counts_per_frame = 14.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = false;
    config.max_prediction_lead_percent = 35.0f;
    config.predicted_gain = 0.5f;
    Aim aim(config);
    const auto at = [](std::int64_t ns) {
        return std::chrono::steady_clock::time_point(
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::nanoseconds(ns)));
    };
    int window_rows = 0;
    float previous_error = 0.0f;
    std::int64_t previous_observation_ns = 0;
    for (const auto& sample : kSamples) {
        if (sample.clock_reset) aim.reset();
        auto frame = make_frame(sample.sequence, at(sample.observation_ns));
        frame.control_at = at(sample.control_ns);
        frame.lock_active = sample.lock_active;
        frame.source_pixels_per_roi_pixel_x = 1.0f;
        frame.source_pixels_per_roi_pixel_y = 1.0f;
        for (int index = 0; index < sample.detection_count; ++index) {
            frame.detections.push_back(sample.detections[static_cast<std::size_t>(index)]);
        }
        const auto result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS,
               "新实际异号边前缀必须正常处理每个公开输入");
        if (result.has_command) {
            // 只确认本次请求；原 offset 为零的帧不代表真实设备即时响应。
            expect(aim.record_backend_completed_command(
                       frame.sequence, at(sample.control_ns + sample.backend_offset_ns),
                       frame.lock_active ? result.command.dx_counts : 0,
                       frame.lock_active ? result.command.dy_counts : 0),
                   "实际异号边回归必须成功确认本分支自身请求");
        }
        if (sample.pixel_matched) {
            record_historical_y(sample.sequence, result.command.dy_counts, sample.expected_dy, "精确像素前缀必须保持原 Y 请求");
        }
        const float error = result.target.base_aim_x - frame.control_center_x;
        expect((!result.has_target || result.command.dx_counts * error >= 0.0f) &&
                   std::hypot(static_cast<float>(result.command.dx_counts),
                              static_cast<float>(result.command.dy_counts)) <= 14.0f,
               "实际异号边响应不得违反当前方向或既有二维上限");
        if (sample.sequence < 1482 || sample.sequence > 1485) continue;
        expect(frame.lock_active && result.control.evaluated &&
                   result.has_target && error < 0.0f &&
                   (window_rows == 0 || error < previous_error) &&
                   sample.observation_ns > previous_observation_ns &&
                   result.control.reverse_translation_raw_left_x_roi_pixels *
                       result.control.reverse_translation_raw_right_x_roi_pixels < 0.0f,
               "实际窗口必须保持新鲜异号边与同向位置误差持续增长的前提");
        // 这四帧的离线背景位移支持目标持续同向；背景不传入 Aim。
        // 检查公开运动追加没有耗尽，不预设内部 observer 值或整数输出额度。
        expect(result.control.modelled_response_x_counts * error > 0.0f,
               "该实际四帧窗口不得把已有同向运动请求耗为零");
        ++window_rows;
        previous_error = error;
        previous_observation_ns = sample.observation_ns;
    }
    expect(window_rows == 4, "实际异号边响应窗口必须完整覆盖四个原始输入");
}

void test_opposed_width_stop_and_release() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.acquisition_range_percent = 100.0f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.4f;
    config.max_counts_per_frame = 14.0f;
    config.deadzone_pixels = 1.5f;
    config.enable_prediction = false;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.body_aim_height_ratio = 0.5f;
    for (int direction : {-1, 1}) {
        Aim aim(config);
        std::array<int, 4> delayed_commands{};
        float world_x = 24.0f * direction;
        float camera_x = 0.0f;
        int tail_commands = 0;
        bool established_motion = false;
        std::uint64_t stable_track_id = 0;
        int opposed_before_release = 0;
        float tail_max_error = 0.0f;
        const auto base = std::chrono::steady_clock::time_point(
            std::chrono::seconds(100));
        for (int index = 0; index < 900; ++index) {
            const auto slot = static_cast<std::size_t>(index % 4);
            // 固定的既有测试模型，实际像素由候选自己的请求驱动。
            // 它仅约束停止/噪声稳定性，不代表真实 KMBOX 的响应模型。
            camera_x += delayed_commands[slot] /
                config.counts_per_pixel_x * 0.20f;
            delayed_commands[slot] = 0;
            if (index < 120) {
                world_x += direction * (320.0f * 0.75f) / 240.0f;
            }
            const float noise = index >= 120
                ? (index % 2 == 0 ? 1.0f : -1.0f) *
                      config.deadzone_pixels * 0.25f
                : 0.0f;
            auto frame = make_frame(
                static_cast<std::uint64_t>(index + 1),
                base + std::chrono::microseconds(index * 4167LL));
            frame.control_at = frame.captured_at + std::chrono::milliseconds(1);
            frame.lock_active = !(index >= 720 && index < 780);
            frame.detections = {body_box(
                160.0f + world_x - camera_x, 160.0f, 44.8f, 89.6f)};
            frame.detections.front().x1 -= noise;
            frame.detections.front().x2 += noise;
            const auto result = aim.process(frame);
            if (index >= 540 && index < 720 &&
                result.control.reverse_translation_raw_left_x_roi_pixels *
                    result.control.reverse_translation_raw_right_x_roi_pixels < 0.0f) {
                ++opposed_before_release;
            }

            expect(result.status == AimStatus::SUCCESS && result.has_target,
                   "宽度噪声及松键重锁必须保留合法目标");
            if (stable_track_id == 0) stable_track_id = result.target.track_id;
            if (index < 720) {
                expect(result.target.track_id == stable_track_id,
                       "停止前后不能靠更换目标清除待验证的运动历史");
            }
            if (index < 120 &&
                direction * result.control.modelled_response_x_counts > 0.0f) {
                established_motion = true;
            }
            const int dx = result.has_command ? result.command.dx_counts : 0;
            if (result.has_command) {
                expect(aim.record_backend_completed_command(
                           frame.sequence,
                           frame.control_at + std::chrono::microseconds(100),
                           frame.lock_active ? dx : 0,
                           frame.lock_active ? result.command.dy_counts : 0),
                       "松键时只能确认未应用零量，锁键时只确认本次请求");
            }
            expect(dx * (result.target.base_aim_x - 160.0f) >= 0.0f &&
                       result.command.dy_counts == 0 &&
                       std::abs(dx) <= 14,
                   "死区噪声状态不得生成反向、跨轴或超上限请求");
            // 与 Runtime 的锁键执行边界相同：预计算结果不等于已应用量。
            if (frame.lock_active) delayed_commands[slot] = dx;
            if (index >= 540) {
                tail_commands += std::abs(delayed_commands[slot]);
                tail_max_error = std::max(
                    tail_max_error, std::fabs(world_x - camera_x));
            }
        }
        expect(established_motion, "停止前必须确实建立同向运动请求");
        expect(opposed_before_release == 180,
               "无 reset 的停止尾段必须确实覆盖持续异号形变");
        std::cout << "width-stop direction=" << direction << " tail_commands=" << tail_commands
                  << " tail_max_error=" << tail_max_error << " opposed_before_release="
                  << opposed_before_release << "\n";
        expect(tail_commands == 0 && tail_max_error <= config.deadzone_pixels,
               "保留的 X 状态必须在停止、持续死区噪声、松键与重锁后安静收敛；"
               "尾部请求/误差=" + std::to_string(tail_commands) + "/" +
                   std::to_string(tail_max_error));
    }
}


void test_partial_body_reference_obeys_current_visible_window() {
    const auto base = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    for (const float scale : {1.0f, 2.0f}) {
        for (const float side : {-1.0f, 1.0f}) {
            for (const float visible_fraction : {0.50f, 0.70f}) {
                for (const float range_percent : {25.0f, 50.0f}) {
                    for (const float height_ratio : {0.25f, 0.65f}) {
                        AimConfig config;
                        config.min_confirmed_hits = 1;
                        config.acquisition_range_percent = 150.0f;
                        config.body_aim_range_percent = range_percent;
                        config.body_aim_height_ratio = height_ratio;
                        Aim aim(config);
                        std::uint64_t track_id = 0;
                        int partial_checks = 0;
                        float first_partial_base = 0.0f;
                        float last_partial_base = 0.0f;
                        for (int index = 0; index < 72; ++index) {
                            const bool partial = index >= 36 && index < 52;
                            const float true_x = (110.0f +
                                std::clamp(index - 35, 0, 16) * 0.25f) * scale;
                            const float full_width = 40.0f * scale;
                            AimFrame frame = make_frame(index + 1,
                                base + std::chrono::microseconds(index * 4167));
                            frame.roi_width = frame.roi_height =
                                static_cast<int>(320.0f * scale);
                            frame.control_center_x = frame.control_center_y =
                                160.0f * scale;
                            frame.detections = {body_box(
                                true_x + (partial ? side * full_width *
                                    (1.0f - visible_fraction) * 0.5f : 0.0f),
                                160.0f * scale,
                                full_width * (partial ? visible_fraction : 1.0f),
                                80.0f * scale)};
                            const AimResult result = aim.process(frame);
                            expect(result.has_target,
                                   "身体参考可见投影：原完整/裁切/恢复输入均须保留目标");
                            if (!result.has_target) continue;
                            if (track_id == 0) track_id = result.target.track_id;
                            expect(result.target.track_id == track_id,
                                   "身体参考可见投影不得通过换身份重建状态");
                            if (partial) {
                                expect_visible_body_reference(
                                    result, frame.detections.front(), true_x,
                                    range_percent, 0.001f * scale,
                                    "已知恒宽身体的当前参考（含确认前两帧）");
                                ++partial_checks;
                                if (index == 36)
                                    first_partial_base = result.target.base_aim_x;
                                if (index == 51)
                                    last_partial_base = result.target.base_aim_x;
                            } else {
                                expect_current_horizontal_base(
                                    result, "完整身体及首帧恢复不得残留部分参考");
                            }
                            const float expected_y = result.target.y1 +
                                (result.target.y2 - result.target.y1) * height_ratio;
                            expect(std::fabs(result.target.base_aim_y - expected_y) <=
                                       0.001f * scale,
                                   "部分身体 X 参考不得替换配置的 Y 身体比例");
                        }
                        expect(partial_checks == 16 &&
                                   last_partial_base - first_partial_base > scale,
                               "身体参考必须随当前可见边移动，不得冻结历史完整框位置");
                    }
                }
            }
        }
    }
}

void test_partial_body_reference_does_not_replace_other_geometry() {
    const auto base = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    // 对称缩宽、整框共同平移、只有纵向裁切都没有同一身体的单侧缺失。
    // 后两项分别验证 head-only 和带头部关联的身体路径保留原比例语义。
    for (int geometry = 0; geometry < 6; ++geometry) {
        for (const float side : {-1.0f, 1.0f}) {
            AimConfig config;
            config.min_confirmed_hits = 1;
            config.acquisition_range_percent = 150.0f;
            config.body_aim_height_ratio = 0.65f;
            Aim aim(config);
            std::uint64_t track_id = 0;
            for (int index = 0; index < 72; ++index) {
                const bool changed = index >= 36 && index < 52;
                AimFrame frame = make_frame(index + 1,
                    base + std::chrono::microseconds(index * 4167));
                float center_x = 110.0f;
                float width = 40.0f;
                float center_y = 160.0f;
                float height = 80.0f;
                if (changed && geometry == 0) width *= 0.5f;
                if (changed && geometry == 1) center_x += side * 4.0f;
                if (changed && geometry == 2) {
                    center_y += side * 20.0f;
                    height *= 0.5f;
                }
                if (changed && geometry == 5) {
                    // 每帧更换被裁侧，不能拼成持续同侧的已确认窄框。
                    center_x += side * ((index % 2) == 0 ? 10.0f : -10.0f);
                    width *= 0.5f;
                }
                if (geometry == 3) {
                    frame.detections = {head_box(
                        center_x + (changed ? side * 3.5f : 0.0f),
                        center_y, changed ? 7.0f : 14.0f, 14.0f)};
                } else {
                    if (changed && geometry == 4) {
                        center_x += side * 10.0f;
                        width *= 0.5f;
                    }
                    frame.detections = {body_box(center_x, center_y, width, height)};
                    if (geometry == 4 && index < 44) {
                        // 半框建立后让头部消失，仍保留已有头部引导比例。
                        frame.detections.push_back(head(center_x, center_y - 24.0f));
                    }
                }
                const AimResult result = aim.process(frame);
                expect(result.has_target, "非部分身体几何反证必须保留目标");
                if (!result.has_target) continue;
                if (track_id == 0) track_id = result.target.track_id;
                expect(result.target.track_id == track_id,
                       "非部分身体几何反证不得换身份规避当前点检查");
                if (changed && geometry == 5) {
                    expect_visible_body_reference(
                        result, frame.detections.front(), 110.0f,
                        config.body_aim_range_percent, 0.001f,
                        "交替裁侧只能使用当前参考与当前可见安全窗");
                    expect(result.target.x2 - result.target.x1 >= 36.0f,
                           "交替裁侧不得累计成持续窄框确认");
                } else {
                    expect_current_horizontal_base(result,
                        "对称/共同平移/纵向/头部几何不得误用部分身体参考，case=" +
                            std::to_string(geometry));
                }
            }
        }
    }
}

void test_partial_body_reference_clears_after_gap_and_reset() {
    const auto base = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    for (const bool reset : {false, true}) {
        for (const float side : {-1.0f, 1.0f}) {
            AimConfig config;
            config.min_confirmed_hits = 1;
            config.acquisition_range_percent = 150.0f;
            Aim aim(config);
            int reacquired_checks = 0;
            for (int index = 0; index < 64; ++index) {
                if (reset && index == 44) aim.reset();
                AimFrame frame = make_frame(index + 1,
                    base + std::chrono::microseconds(index * 4167));
                const bool partial = index >= 36;
                if (index != 44) {
                    frame.detections = {body_box(
                        110.0f + (partial ? side * 6.0f : 0.0f),
                        160.0f, partial ? 28.0f : 40.0f, 80.0f)};
                }
                const AimResult result = aim.process(frame);
                if (index < 45) continue;
                expect(result.has_target,
                       "gap/reset 后继续相同可见身体必须重新建立当前目标");
                if (!result.has_target) continue;
                expect_current_horizontal_base(result,
                    "gap/reset 后缺少完整宽证据不得复用前段身体参考");
                ++reacquired_checks;
            }
            expect(reacquired_checks == 19,
                   "gap/reset 身体参考清理必须覆盖全部后继原输入");
        }
    }
}

void test_vertical_jump_pose_protection_keeps_configured_aim_height() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.acquisition_range_percent = 150.0f;
    Aim aim(config);
    const auto base =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    float maximum_ratio_error = 0.0f;
    int boundary_frames = 0;
    int legacy_inner_boundary_frames = 0;
    std::vector<float> tracking_errors;
    std::vector<float> tracking_error_second_differences;
    float previous_tracking_error = 0.0f;
    float previous_previous_tracking_error = 0.0f;

    for (int index = 0; index < 480; ++index) {
        // 一次升降各持续 30 帧，叠加逐帧宽高形变，复现实机超级跳中
        // “1 人框 + 1 头框”始终存在但旧绝对锚点被姿态保护冻结的反例。
        const int phase_index = index % 60;
        const float jump_phase = phase_index <= 30
                                     ? static_cast<float>(phase_index)
                                     : static_cast<float>(60 - phase_index);
        const float true_aim_y = 220.0f - jump_phase * 3.0f;
        const float pose_phase = (index % 2) == 0 ? -1.0f : 1.0f;
        const float height = 86.0f + pose_phase * 5.0f;
        const float observed_aim_y = true_aim_y + pose_phase * 1.5f;
        const float center_y =
            observed_aim_y + height * (0.5f - config.body_aim_height_ratio);
        AimFrame frame =
            make_frame(static_cast<std::uint64_t>(index + 1),
                       base + std::chrono::microseconds(index * 4167));
        frame.detections = {body_box(160.0f, center_y, 42.0f, height),
                            head(160.0f, center_y - height * 0.30f)};
        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "垂直跳跃形变回归必须持续保留确认目标");
        if (index < 60 || !result.has_target) continue;

        const float tracked_height =
            result.target.y2 - result.target.y1;
        const float ratio = tracked_height > 0.0f
            ? (result.target.base_aim_y - result.target.y1) /
                tracked_height
            : -1.0f;
        maximum_ratio_error = std::max(
            maximum_ratio_error,
            std::fabs(ratio - config.body_aim_height_ratio));
        if (ratio <= 0.001f || ratio >= 0.999f) {
            ++boundary_frames;
        }
        const float lower_legacy_boundary =
            config.body_aim_height_ratio - 0.05f;
        const float upper_legacy_boundary =
            config.body_aim_height_ratio + 0.05f;
        if (std::fabs(ratio - lower_legacy_boundary) < 0.0001f ||
            std::fabs(ratio - upper_legacy_boundary) < 0.0001f) {
            ++legacy_inner_boundary_frames;
        }
        const float tracking_error = result.target.base_aim_y - true_aim_y;
        tracking_errors.push_back(std::fabs(tracking_error));
        if (tracking_errors.size() >= 3) {
            tracking_error_second_differences.push_back(std::fabs(
                tracking_error - 2.0f * previous_tracking_error +
                previous_previous_tracking_error));
        }
        previous_previous_tracking_error = previous_tracking_error;
        previous_tracking_error = tracking_error;
    }

    std::sort(tracking_errors.begin(), tracking_errors.end());
    std::sort(tracking_error_second_differences.begin(),
              tracking_error_second_differences.end());
    const float tracking_error_p95 = tracking_errors[
        static_cast<std::size_t>(tracking_errors.size() * 0.95f)];
    const float tracking_error_second_p95 =
        tracking_error_second_differences[static_cast<std::size_t>(
            tracking_error_second_differences.size() * 0.95f)];
    expect(maximum_ratio_error <= 0.10f && boundary_frames == 0 &&
               legacy_inner_boundary_frames <= 2 &&
               tracking_error_p95 <= 6.0f &&
               tracking_error_second_p95 <= 4.5f,
           "超级跳 Y 基础特征必须连续跟随真实平移，不能驻留旧 ±5% 内窗"
           "或触碰完整框边界；最大比例偏差/完整边界帧/旧内窗边界帧/"
           "误差P95/误差二阶P95=" +
               std::to_string(maximum_ratio_error) + "/" +
               std::to_string(boundary_frames) + "/" +
               std::to_string(legacy_inner_boundary_frames) + "/" +
               std::to_string(tracking_error_p95) + "/" +
               std::to_string(tracking_error_second_p95));
}

void test_body_aim_range_is_static_safe_and_motion_bounded() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.body_aim_range_percent = 40.0f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);

    AimFrame still = make_frame(1, base);
    still.detections = {body_box(150.0f, 160.0f, 100.0f, 100.0f)};
    const AimResult still_result = aim.process(still);
    AimFrame moving = make_frame(2, base + std::chrono::milliseconds(40));
    moving.detections = {body_box(190.0f, 160.0f, 100.0f, 100.0f)};
    const AimResult moving_result = aim.process(moving);
    const float min_x = moving_result.target.x1 + 30.0f;
    const float max_x = moving_result.target.x2 - 30.0f;
    expect(still_result.has_target &&
               std::fabs(still_result.target.base_aim_x - 150.0f) < 0.1f &&
               moving_result.has_target &&
               std::fabs(moving_result.target.base_aim_x -
                         (moving_result.target.x1 + moving_result.target.x2) * 0.5f) < 0.1f &&
               moving_result.target.base_aim_x >= min_x &&
               moving_result.target.base_aim_x <= max_x,
           "静止和移动目标都直接使用配置内窗中的稳定基础点");
}

void test_multi_target_crossing_keeps_selected_identity() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.switch_confirm_frames = 3;
    config.switch_cooldown_frames = 3;
    config.max_center_distance = 0.35f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    const float right_positions[] = {
        100.0f, 115.0f, 130.0f, 145.0f, 160.0f, 175.0f, 190.0f};
    const float left_positions[] = {
        260.0f, 240.0f, 220.0f, 200.0f, 180.0f, 160.0f, 140.0f};

    std::uint64_t selected_id = 0;
    AimResult last;
    for (std::size_t index = 0; index < 7; ++index) {
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::milliseconds(index * 10));
        if ((index % 2U) == 0U) {
            frame.detections = {
                body(right_positions[index], 160.0f),
                body(left_positions[index], 160.0f)};
        } else {
            frame.detections = {
                body(left_positions[index], 160.0f),
                body(right_positions[index], 160.0f)};
        }
        last = aim.process(frame);
        expect(last.has_target, "双目标交叉期间每帧都应保留已确认目标");
        if (index == 0) selected_id = last.target.track_id;
        expect(last.target.track_id == selected_id,
               "双目标交叉和检测顺序变化不得造成无确认的锁定切换");
    }
    expect(last.target.aim_x > 175.0f,
           "交叉结束后选中轨迹应继续沿原方向移动，不能交换为反向目标，实际 aim_x=" +
               std::to_string(last.target.aim_x));
}

void test_tentative_duplicate_cannot_steal_confirmed_observation() {
    AimConfig config;
    config.min_confirmed_hits = 2;
    config.deadzone_pixels = 0.0f;
    config.max_center_distance = 0.25f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);

    AimFrame first = make_frame(1, base);
    first.detections = {body(150.0f, 160.0f)};
    expect(!aim.process(first).has_target,
           "首帧暂定轨迹不得提前成为目标");

    AimFrame second = make_frame(
        2, base + std::chrono::milliseconds(10));
    second.detections = {body(154.0f, 160.0f)};
    const AimResult confirmed = aim.process(second);
    expect(confirmed.has_target && !confirmed.target.predicted,
           "连续人体观测必须先建立确认轨迹");
    const std::uint64_t confirmed_id = confirmed.target.track_id;

    // 真机 Run 中第二个人体框只出现一帧：既有轨迹匹配主框，额外框
    // 创建暂定候选；下一帧单框更靠近候选时，候选也不能抢走观测。
    AimFrame duplicate = make_frame(
        3, base + std::chrono::milliseconds(20));
    duplicate.detections = {
        body(158.0f, 160.0f), body(170.0f, 160.0f)};
    const AimResult duplicate_result = aim.process(duplicate);
    AimFrame single = make_frame(
        4, base + std::chrono::milliseconds(30));
    single.detections = {body(168.0f, 160.0f)};
    const AimResult single_result = aim.process(single);

    expect(duplicate_result.has_target && single_result.has_target &&
               duplicate_result.target.track_id == confirmed_id &&
               single_result.target.track_id == confirmed_id &&
               !single_result.target.predicted,
           "短暂重复人体框消失后，确认轨迹必须优先消费唯一观测，禁止候选抢占");
}

void test_confirmed_duplicate_cannot_starve_selected_observation() {
    AimConfig config;
    config.min_confirmed_hits = 2;
    config.deadzone_pixels = 0.0f;
    config.max_center_distance = 0.25f;
    config.switch_confirm_frames = 3;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);

    AimFrame first = make_frame(1, base);
    first.detections = {body(150.0f, 160.0f)};
    aim.process(first);
    AimFrame second = make_frame(
        2, base + std::chrono::milliseconds(10));
    second.detections = {body(154.0f, 160.0f)};
    const AimResult confirmed = aim.process(second);
    const std::uint64_t selected_id = confirmed.target.track_id;

    // 真机 Run 的重复人体框并非只出现一帧：重叠候选可在两帧后也进入
    // CONFIRMED。它消失为单框时，唯一观测若略靠近重复轨迹，原锁定会
    // 先滑入 LOST 两帧再切 ID，造成“非零追赶—硬零—新 ID 跳变”。
    AimFrame duplicate_once = make_frame(
        3, base + std::chrono::milliseconds(20));
    duplicate_once.detections = {
        body(158.0f, 160.0f), body(170.0f, 160.0f)};
    aim.process(duplicate_once);
    AimFrame duplicate_twice = make_frame(
        4, base + std::chrono::milliseconds(30));
    duplicate_twice.detections = {
        body(162.0f, 160.0f), body(172.0f, 160.0f)};
    aim.process(duplicate_twice);
    AimFrame single = make_frame(
        5, base + std::chrono::milliseconds(40));
    single.detections = {body(172.0f, 160.0f)};
    const AimResult result = aim.process(single);

    expect(confirmed.has_target && result.has_target &&
               result.target.track_id == selected_id &&
               !result.target.predicted,
           "重叠重复轨迹已确认后，唯一可行观测仍应优先维持当前锁定，"
           "不得先进入 LOST 再切换 ID");
}

void test_selected_association_bias_does_not_hijack_distinct_target() {
    AimConfig config;
    config.min_confirmed_hits = 2;
    config.deadzone_pixels = 0.0f;
    config.max_center_distance = 0.25f;
    config.switch_confirm_frames = 3;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);

    AimFrame first = make_frame(1, base);
    first.detections = {body(150.0f, 160.0f)};
    aim.process(first);
    AimFrame second = make_frame(
        2, base + std::chrono::milliseconds(10));
    second.detections = {body(154.0f, 160.0f)};
    const AimResult selected = aim.process(second);

    AimFrame two_targets_once = make_frame(
        3, base + std::chrono::milliseconds(20));
    two_targets_once.detections = {
        body(158.0f, 160.0f), body(190.0f, 160.0f)};
    aim.process(two_targets_once);
    AimFrame two_targets_twice = make_frame(
        4, base + std::chrono::milliseconds(30));
    two_targets_twice.detections = {
        body(162.0f, 160.0f), body(194.0f, 160.0f)};
    aim.process(two_targets_twice);

    AimResult missing_selected;
    std::string switch_trace;
    for (int index = 0; index < 3; ++index) {
        AimFrame only_distinct = make_frame(
            static_cast<std::uint64_t>(5 + index),
            base + std::chrono::milliseconds(40 + index * 10));
        only_distinct.detections = {
            body(198.0f + index * 4.0f, 160.0f)};
        missing_selected = aim.process(only_distinct);
        switch_trace += std::to_string(missing_selected.target.track_id) + ":" +
            (missing_selected.target.predicted ? "P" : "O") + ":" +
            std::to_string(missing_selected.target.aim_x) + ";";
        if (index == 0) {
            expect(missing_selected.has_target &&
                       missing_selected.target.track_id ==
                           selected.target.track_id &&
                       missing_selected.target.predicted,
                   "当前目标真实缺失时，软关联优先权不得劫持明显分离的另一目标");
        }
    }
    expect(missing_selected.has_target &&
               missing_selected.target.track_id != selected.target.track_id &&
               !missing_selected.target.predicted,
           "明显分离的已确认目标连续领先后仍必须按既有三帧门切换，trace=" +
               switch_trace);
}

void test_loss_prediction_does_not_compound_time() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.max_lost_frames = 4;
    config.deadzone_pixels = 0.0f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);

    AimFrame first = make_frame(1, base);
    first.detections = {body(100.0f, 160.0f)};
    aim.process(first);
    AimFrame second = make_frame(2, base + std::chrono::milliseconds(10));
    second.detections = {body(110.0f, 160.0f)};
    aim.process(second);

    const AimResult lost_once = aim.process(
        make_frame(3, base + std::chrono::milliseconds(20)));
    const AimResult lost_twice = aim.process(
        make_frame(4, base + std::chrono::milliseconds(30)));
    const float first_step = lost_once.target.aim_x - 107.2f;
    const float second_step = lost_twice.target.aim_x -
                              lost_once.target.aim_x;
    expect(lost_once.has_target && lost_twice.has_target &&
               lost_once.target.predicted && lost_twice.target.predicted &&
               std::fabs(first_step - second_step) < 0.25f,
           "连续丢帧只能推进新增时间区间，实际 first=" +
               std::to_string(first_step) + " second=" +
               std::to_string(second_step));
}

void test_observation_age_adds_bounded_lead() {
    AimConfig config;
    config.enable_prediction = true;
    config.max_prediction_lead_percent = 5.0f;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.max_counts_per_frame = 1000.0f;
    FixedCameraPredictionAim aged(config);
    FixedCameraPredictionAim fresh(config);
    const auto now = std::chrono::steady_clock::now();

    AimFrame aged_first = make_frame(1, now - std::chrono::milliseconds(60));
    aged_first.detections = {body(200.0f, 160.0f)};
    aged.process(aged_first);
    AimFrame aged_second = make_frame(2, now - std::chrono::milliseconds(50));
    aged_second.detections = {body(210.0f, 160.0f)};
    const AimResult aged_result = aged.process(aged_second);

    const auto future = now + std::chrono::seconds(1);
    AimFrame fresh_first = make_frame(1, future);
    fresh_first.detections = {body(200.0f, 160.0f)};
    fresh.process(fresh_first);
    AimFrame fresh_second = make_frame(2, future +
        std::chrono::milliseconds(10));
    fresh_second.detections = {body(210.0f, 160.0f)};
    const AimResult fresh_result = fresh.process(fresh_second);

    expect(aged_result.has_target && fresh_result.has_target &&
               aged_result.target.aim_x > fresh_result.target.aim_x + 2.0f,
           "控制点必须按真实观测年龄沿估计速度提前，不能只追逐过期位置");
    expect(aged_result.target.aim_x - fresh_result.target.aim_x < 20.0f,
           "观测年龄提前必须受目标框尺度安全上限约束");
    expect(aged_result.target.base_aim_x >= aged_result.target.x1 &&
               aged_result.target.base_aim_x <= aged_result.target.x2 &&
               aged_result.target.base_aim_y >= aged_result.target.y1 &&
               aged_result.target.base_aim_y <= aged_result.target.y2,
           "预测开启时基础追踪点仍必须始终位于选中模型框内");
    expect(aged_result.target.lead_active &&
               aged_result.target.lead_x > 0.0f &&
               std::hypot(aged_result.target.lead_x,
                          aged_result.target.lead_y) <=
                   std::hypot(40.0f, 80.0f) * 0.05f + 0.01f &&
               aged_result.target.observation_age_ms > 0.0f &&
               std::fabs(aged_result.target.aim_x -
                         aged_result.target.base_aim_x -
                         aged_result.target.lead_x) < 0.01f,
           "提前诊断必须准确记录基础点、实际提前向量和观测年龄，且不能越过用户最大提前距离");
}

void test_prediction_lead_can_leave_box_with_bounded_distance() {
    AimConfig config;
    config.enable_prediction = true;
    config.max_prediction_lead_percent = 50.0f;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.max_counts_per_frame = 1000.0f;
    FixedCameraPredictionAim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);

    for (int index = 0; index < 3; ++index) {
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::milliseconds(index * 10));
        frame.control_at = frame.captured_at + std::chrono::milliseconds(100);
        frame.control_center_x = 60.0f;
        frame.detections = {body(100.0f + index * 20.0f, 160.0f)};
        const AimResult result = aim.process(frame);
        if (index != 2) continue;

        const float maximum_lead = std::hypot(40.0f, 80.0f) * 0.50f;
        expect(result.has_target && result.target.lead_active &&
                   result.target.base_aim_x >= result.target.x1 &&
                   result.target.base_aim_x <= result.target.x2 &&
                   result.target.aim_x > result.target.x2 &&
                   std::hypot(result.target.lead_x,
                              result.target.lead_y) <= maximum_lead + 0.01f,
               "预测点应允许越出目标框，同时严格受最大提前距离门禁约束");
    }
}

void test_close_observed_boxes_intersect_control_range() {
    AimConfig config;
    config.person_class_ids = {0, 2};
    config.head_class_ids = {1, 3};
    config.acquisition_range_percent = 90.0f;
    config.body_aim_height_ratio = 0.16f;
    config.body_aim_range_percent = 50.0f;
    const auto base = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    const auto observe = [&](Aim& aim, const std::vector<Detection>& detections) {
        AimResult result;
        for (int index = 0; index < 2; ++index) {
            auto frame = make_frame(index + 1, base + std::chrono::milliseconds(index * 10));
            frame.lock_active = true;
            frame.detections = detections;
            result = aim.process(frame);
        }
        return result;
    };

    // 本场采集 1301 的完整检测帧；重复两帧仅用于确认轨迹，不伪称原现场连续帧。
    const Detection sample1301{0.0f, 0.0f, 114.0f, 281.0f, 0.3740234375f, 2};
    Aim single(config);
    const auto first = observe(single, {sample1301});
    expect(first.has_target && first.range_allows_control && first.control.evaluated,
           "真实完整帧1301：贴脸身体与范围圆相交时，瞄点在圆外仍须允许控制");
    if (first.has_target) {
        expect(std::fabs(first.target.base_aim_x - 57.0f) < 0.001f &&
                   std::fabs(first.target.base_aim_y - 44.96f) < 0.001f,
               "范围几何修复不得把真实帧1301的瞄点改成框边缘");
    }
    auto lost = make_frame(3, base + std::chrono::milliseconds(20));
    lost.lock_active = true;
    const auto coast = single.process(lost);
    expect(!coast.range_allows_control && !coast.has_command,
           "丢失观测的旧大框不得继续借助框相交取得圆外控制资格");

    Aim pair(config);
    const auto second = observe(pair, {
        {0.0f, 0.0f, 56.40625f, 206.25f, 0.381591796875f, 2},
        {226.0f, 1.25f, 320.0f, 278.5f, 0.30224609375f, 2}});
    expect(second.has_target && second.range_allows_control && second.control.evaluated,
           "真实完整帧1563：两个部分可见身体的瞄点均出圆，仍须从相交框选择目标");

    // 1074 的单框隔离反例；完整帧另有圈内身体，不能据此声称当时整体无目标。
    Aim containing(config);
    expect(observe(containing, {{134.25f, 0.0f, 320.0f, 191.25f, 0.361572265625f, 2}})
               .range_allows_control,
           "真实框1074：身体已覆盖准星时不能仅因高位瞄点在圆外而拒绝");

    Aim tangent(config);
    expect(observe(tangent, {{304.0f, 150.0f, 320.0f, 200.0f, 0.9f, 2}}).range_allows_control,
           "身体框与范围圆相切时应允许控制");
    for (const auto& rejected : std::vector<Detection>{
            {305.0f, 150.0f, 319.0f, 200.0f, 0.9f, 2},
            {270.0f, 270.0f, 320.0f, 320.0f, 0.9f, 2},
            {0.0f, 0.0f, 114.0f, 281.0f, 0.09f, 2},
            {0.0f, 0.0f, 114.0f, 281.0f, 0.9f, 99}}) {
        Aim negative(config);
        const auto result = observe(negative, {rejected});
        expect(!result.has_target && !result.range_allows_control && !result.has_command,
               "范围完全分离、角落不相交、弱置信度与未选类别必须继续拒绝");
    }
}

void test_dynamic_control_range_does_not_reduce_observation() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.max_center_distance = 0.50f;
    config.acquisition_range_percent = 60.0f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);

    AimFrame acquired = make_frame(1, base);
    acquired.detections = {body(200.0f, 160.0f)};
    const AimResult first = aim.process(acquired);

    AimFrame locked = make_frame(2, base + std::chrono::milliseconds(10));
    locked.lock_active = true;
    locked.detections = {body(210.0f, 160.0f)};
    const AimResult second = aim.process(locked);

    AimFrame outside = make_frame(3, base + std::chrono::milliseconds(20));
    outside.lock_active = true;
    outside.detections = {body(310.0f, 160.0f)};
    const AimResult third = aim.process(outside);

    AimFrame returned = make_frame(4, base + std::chrono::milliseconds(30));
    returned.lock_active = true;
    returned.detections = {body(220.0f, 160.0f)};
    const AimResult fourth = aim.process(returned);

    expect(first.has_target && second.has_target &&
               second.target.track_id == first.target.track_id &&
               second.range_locked &&
               second.active_range_radius <
                   second.acquisition_range_radius,
           "按住控制后应在已预选轨迹上动态收缩范围，范围外挑战者不能立即切换");
    expect(third.has_target &&
               third.target.track_id == first.target.track_id &&
               !third.range_allows_control && !third.has_command,
           "目标越出控制范围时必须继续更新同一轨迹，只暂停鼠标命令");
    expect(fourth.has_target &&
               fourth.target.track_id == first.target.track_id &&
               fourth.range_allows_control && fourth.control.evaluated,
           "同一目标回到动态范围后应保持轨迹并继续计算，过渡首帧允许零命令");
    bool resumed_command_seen = false;
    for (int index = 1; index <= 11; ++index) {
        AimFrame continued = make_frame(
            static_cast<std::uint64_t>(4 + index),
            base + std::chrono::milliseconds(30 + index * 10));
        continued.lock_active = true;
        continued.detections = {body(220.0f, 160.0f)};
        const AimResult result = aim.process(continued);
        expect(result.has_target && result.target.track_id == first.target.track_id &&
                   result.range_allows_control && result.control.evaluated,
               "范围恢复后的接管过渡必须保持同轨迹和有效控制");
        resumed_command_seen = resumed_command_seen || result.has_command;
    }
    expect(resumed_command_seen,
           "范围恢复后必须在有效接管过渡内重新发出命令，不能永久停发");
}

constexpr std::array<double, 3> kPredictionTimingCadences{
    60.0, 120.0, 240.0};
constexpr double kSubMillisecondPredictionTimingCadence = 2000.0;

enum class PredictionTimingAxis {
    HORIZONTAL,
    VERTICAL,
};

enum class PredictionTimingDelay {
    DISABLED,
    ENABLED,
};

enum class PredictionTimingCommands {
    DISABLED,
    COMPLETE,
};

PredictionTimingAxis prediction_timing_axis(bool vertical) {
    return vertical ? PredictionTimingAxis::VERTICAL
                    : PredictionTimingAxis::HORIZONTAL;
}

AimConfig prediction_timing_config(
        PredictionTimingDelay delay_mode,
        float max_center_distance = 2.0f,
        PredictionTimingCommands command_mode =
            PredictionTimingCommands::DISABLED) {
    const bool delay_enabled =
        delay_mode == PredictionTimingDelay::ENABLED;
    const bool commands_enabled =
        command_mode == PredictionTimingCommands::COMPLETE;
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = delay_enabled ? 0.0f : 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 4.0f;
    config.counts_per_pixel_y = 4.0f;
    config.max_counts_per_frame = commands_enabled ? 12.0f : 0.0001f;
    config.max_center_distance = max_center_distance;
    config.acquisition_range_percent = 100.0f;
    config.body_aim_height_ratio = 0.50f;
    config.enable_delay_compensation = delay_enabled;
    config.control_delay_ms = delay_enabled ? 15.0f : 0.0f;
    config.max_delay_compensation_ms = 16.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = true;
    return config;
}

struct PredictionTimingDriver {
    PredictionTimingDriver(
            PredictionTimingAxis axis_value,
            PredictionTimingDelay delay_value,
            float max_center_distance = 2.0f,
            PredictionTimingCommands command_value =
                PredictionTimingCommands::DISABLED)
        : config(prediction_timing_config(
              delay_value, max_center_distance, command_value)),
          aim(config),
          axis(axis_value),
          delay_mode(delay_value),
          command_mode(command_value),
          base(std::chrono::steady_clock::now() +
               std::chrono::seconds(1)) {}

    AimResult process(
            std::uint64_t sequence,
            double elapsed_seconds,
            float axis_position,
            float axis_error,
            const std::string& context,
            float orthogonal_position = 160.0f,
            float orthogonal_error = 0.0f,
            bool lock_active = true) {
        AimFrame frame = make_input(
            sequence, elapsed_seconds, axis_position, axis_error,
            orthogonal_position, orthogonal_error);
        frame.lock_active = lock_active;
        AimResult result = aim.process(frame);
        expect_observed_result(result, context);
        if (command_mode == PredictionTimingCommands::COMPLETE &&
            result.has_command && frame.lock_active) {
            expect(aim.record_backend_completed_command(
                       frame.sequence,
                       frame.control_at + std::chrono::microseconds(100),
                       result.command.dx_counts,
                       result.command.dy_counts),
                   context + " 必须记录公开命令的 backend completion");
        }
        return result;
    }

    AimResult process_missing(
            std::uint64_t sequence,
            double elapsed_seconds,
            float axis_position,
            float axis_error,
            const std::string& context) {
        AimFrame frame = make_input(
            sequence, elapsed_seconds, axis_position, axis_error,
            160.0f, 0.0f);
        frame.detections.clear();
        AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target &&
                   result.target.predicted &&
                   result.target.track_id == track_id,
               context + " 短时丢框必须保留同一 predicted Track");
        expect(!result.has_command,
               context + " 短时丢框不得生成控制命令");
        return result;
    }

    void reset_epoch(std::chrono::steady_clock::time_point new_base) {
        aim.reset();
        track_id = 0;
        base = new_base;
    }

    AimFrame make_input(std::uint64_t sequence,
                        double elapsed_seconds,
                        float axis_position,
                        float axis_error,
                        float orthogonal_position,
                        float orthogonal_error) const {
        AimFrame frame = make_frame(
            sequence,
            base + std::chrono::microseconds(
                static_cast<long long>(
                    std::llround(elapsed_seconds * 1000000.0))));
        frame.control_at = frame.captured_at + std::chrono::milliseconds(
            delay_mode == PredictionTimingDelay::ENABLED ? 1 : 4);
        const bool vertical = axis == PredictionTimingAxis::VERTICAL;
        frame.control_center_x = vertical
            ? orthogonal_position - orthogonal_error
            : axis_position - axis_error;
        frame.control_center_y = vertical
            ? axis_position - axis_error
            : orthogonal_position - orthogonal_error;
        frame.lock_active = true;
        frame.detections = {body_box(
            vertical ? orthogonal_position : axis_position,
            vertical ? axis_position : orthogonal_position,
            40.0f, 80.0f)};
        return frame;
    }

    void expect_observed_result(const AimResult& result,
                                const std::string& context) {
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               context + " 必须逐样本命中 Aim::process");
        if (result.has_target) {
            if (track_id == 0) track_id = result.target.track_id;
            expect(result.target.track_id == track_id &&
                       !result.target.predicted &&
                       result.target.matched_observation_valid,
                   context + " 必须保持同一真实观测 Track");
            if (command_mode == PredictionTimingCommands::DISABLED) {
                expect(!result.has_command,
                       context + " 计时夹具不得引入控制命令反馈");
            }
            if (delay_mode == PredictionTimingDelay::DISABLED) {
                expect(!result.target.delay_compensation_active &&
                           std::fabs(
                               result.target.delay_compensation_x) <=
                               0.001f &&
                           std::fabs(
                               result.target.delay_compensation_y) <=
                               0.001f,
                       context + " 必须隔离 delay compensation");
            }
        }
    }

    AimConfig config;
    FixedCameraPredictionAim aim;
    PredictionTimingAxis axis = PredictionTimingAxis::HORIZONTAL;
    PredictionTimingDelay delay_mode = PredictionTimingDelay::DISABLED;
    PredictionTimingCommands command_mode =
        PredictionTimingCommands::DISABLED;
    std::chrono::steady_clock::time_point base{};
    std::uint64_t track_id = 0;
};

float prediction_timing_axis_lead(const AimResult& result,
                                  bool vertical) {
    return vertical ? result.target.lead_y : result.target.lead_x;
}

bool prediction_timing_axis_active(const AimResult& result,
                                   bool vertical) {
    return result.target.lead_active &&
        prediction_timing_axis_lead(result, vertical) > 0.001f;
}

float prediction_timing_linear_transition(double elapsed_seconds,
                                          double start_seconds,
                                          double end_seconds,
                                          float start_value,
                                          float end_value) {
    const float phase = std::clamp(
        static_cast<float>(
            (elapsed_seconds - start_seconds) /
            (end_seconds - start_seconds)),
        0.0f, 1.0f);
    return start_value + (end_value - start_value) * phase;
}

float prediction_timing_first_lifecycle_error(
        double elapsed_seconds,
        double centering_ramp_start_seconds) {
    constexpr double kWarmupStartSeconds = 0.40;
    constexpr double kWarmupEndSeconds = 0.45;
    constexpr double kCenteredStartSeconds = 0.60;
    constexpr float kEnteredErrorPixels = 18.0f;
    if (elapsed_seconds >= centering_ramp_start_seconds) {
        return prediction_timing_linear_transition(
            elapsed_seconds, centering_ramp_start_seconds,
            kCenteredStartSeconds, kEnteredErrorPixels, 0.0f);
    }
    if (elapsed_seconds >= kWarmupStartSeconds) {
        return prediction_timing_linear_transition(
            elapsed_seconds, kWarmupStartSeconds, kWarmupEndSeconds,
            0.0f, kEnteredErrorPixels);
    }
    return 0.0f;
}

float prediction_timing_axis_position(double elapsed_seconds,
                                      float velocity_pixels_per_second =
                                          20.0f) {
    return 140.0f + velocity_pixels_per_second *
        static_cast<float>(elapsed_seconds);
}

float prediction_timing_triangle_position(
        double elapsed_seconds,
        double start_seconds,
        float base_position,
        double half_period_seconds,
        float velocity_pixels_per_second) {
    if (elapsed_seconds < start_seconds) return base_position;
    const double local_seconds = elapsed_seconds - start_seconds;
    const int completed_half_periods = static_cast<int>(
        std::floor(local_seconds / half_period_seconds));
    const double remainder_seconds = local_seconds -
        completed_half_periods * half_period_seconds;
    const bool positive_segment = completed_half_periods % 2 == 0;
    const float completed_displacement = positive_segment
        ? 0.0f
        : velocity_pixels_per_second *
            static_cast<float>(half_period_seconds);
    const float velocity = positive_segment
        ? velocity_pixels_per_second : -velocity_pixels_per_second;
    return base_position + completed_displacement +
        velocity * static_cast<float>(remainder_seconds);
}

template <typename Callback>
void for_each_prediction_timing_sample(double cadence,
                                       double trace_end_seconds,
                                       Callback&& callback) {
    const int sample_count = static_cast<int>(
        std::ceil(trace_end_seconds * cadence));
    for (int sample = 0; sample <= sample_count; ++sample) {
        callback(sample, static_cast<double>(sample) / cadence);
    }
}

void test_prediction_hysteresis_avoids_crosshair_oscillation() {
    AimConfig predicted_config;
    predicted_config.enable_prediction = true;
    predicted_config.min_confirmed_hits = 1;
    predicted_config.deadzone_pixels = 0.0f;
    predicted_config.max_counts_per_frame = 1000.0f;
    AimConfig basic_config = predicted_config;
    basic_config.enable_prediction = false;
    FixedCameraPredictionAim predicted(predicted_config);
    FixedCameraPredictionAim basic(basic_config);
    const auto base = std::chrono::steady_clock::now() -
        std::chrono::milliseconds(100);

    const auto process_pair = [&](std::uint64_t sequence, int milliseconds,
                                  float target_x, float control_x) {
        AimFrame frame = make_frame(
            sequence, base + std::chrono::milliseconds(milliseconds));
        frame.control_at = frame.captured_at + std::chrono::milliseconds(20);
        frame.control_center_x = control_x;
        frame.detections = {body(target_x, 160.0f)};
        return std::pair<AimResult, AimResult>{
            predicted.process(frame), basic.process(frame)};
    };

    process_pair(1, 0, 100.0f, 60.0f);
    process_pair(2, 10, 112.0f, 60.0f);
    process_pair(3, 20, 124.0f, 60.0f);
    const auto moving_away = process_pair(4, 30, 136.0f, 60.0f);
    const auto crossed = process_pair(5, 40, 144.0f, 170.0f);
    const auto settling = process_pair(6, 50, 148.0f, 148.0f);
    AimResult settled = settling.first;
    AimResult settled_basic = settling.second;
    for (int sequence = 7; sequence <= 17; ++sequence) {
        const auto pair = process_pair(
            static_cast<std::uint64_t>(sequence), sequence * 10 - 10,
            148.0f, 148.0f);
        settled = pair.first;
        settled_basic = pair.second;
    }
    std::pair<AimResult, AimResult> rearmed;
    for (int sequence = 18; sequence <= 24; ++sequence) {
        rearmed = process_pair(
            static_cast<std::uint64_t>(sequence), sequence * 10 - 10,
            148.0f + (sequence - 17) * 12.0f, 100.0f);
    }

    expect(moving_away.first.target.aim_x >
               moving_away.first.target.base_aim_x + 1.0f,
           "目标持续远离准星时，开启预测应产生有界提前量");
    expect(std::fabs(crossed.first.target.aim_x -
                     crossed.first.target.base_aim_x) < 0.5f,
           "目标越过准星后必须撤销提前量，不能继续预测到前方造成反向拉回");
    expect(std::fabs(settling.first.target.aim_x -
                     settling.first.target.base_aim_x) < 0.5f &&
               std::fabs(settled.target.aim_x -
                         settled.target.base_aim_x) < 0.5f,
           "归位收敛区内必须保持预测关闭，避免立即重新前探");
    expect(rearmed.first.target.aim_x >
               rearmed.first.target.base_aim_x + 1.0f,
           "目标重新远离并越过进入阈值后才允许再次预测，基础点=" +
               std::to_string(rearmed.first.target.base_aim_x) +
               "，最终点=" + std::to_string(rearmed.first.target.aim_x) +
               "，基础模式点=" +
               std::to_string(rearmed.second.target.aim_x) +
               "，速度=" +
               std::to_string(rearmed.first.target.velocity_x) +
               "，lead_active=" +
               std::to_string(rearmed.first.target.lead_active));
}


// 仅五个无独立Y来源时域夹具启用；X的原断言与driver路径原样保留。
void expect_y_timing_history(bool vertical, bool historical, const std::string& context) {
    if (!vertical) { expect(historical, context); return; }
    std::cout << "[历史Y时域] passed=" << historical << " " << context << '\n';
}

struct YSourceTimingDriver : PredictionTimingDriver {
    static AimConfig base_config(AimConfig value) {
        value.enable_prediction = false;
        return value;
    }
    template <typename... Args>
    explicit YSourceTimingDriver(Args&&... args)
        : PredictionTimingDriver(std::forward<Args>(args)...),
          baseline(base_config(config)) {}
    void check_y(AimFrame frame, const AimResult& result, const std::string& context) {
        if (axis != PredictionTimingAxis::VERTICAL) return;
        const AimResult reference = baseline.process(frame);
        expect(reference.status == AimStatus::SUCCESS &&
                   result.has_target == reference.has_target,
               context + " 无Y来源对照必须合法且保持相同目标存在性");
        if (result.has_target && reference.has_target) {
            expect(result.target.predicted == reference.target.predicted &&
                       std::isfinite(result.target.lead_y) &&
                       std::fabs(result.target.lead_y) <= 0.001f &&
                       std::isfinite(result.target.aim_y) &&
                       std::fabs(result.target.base_aim_y - reference.target.base_aim_y) <= 0.001f &&
                       std::fabs(result.target.aim_y - reference.target.aim_y) <= 0.001f,
                   context + " 无独立Y世界来源必须逐帧回对应基础Y且无旧Y提前");
            expect(std::hypot(float(result.command.dx_counts), float(result.command.dy_counts)) <=
                       config.max_counts_per_frame + 0.001f,
                   context + " Y来源回退仍遵守二维命令上限");
        }
        if (command_mode == PredictionTimingCommands::COMPLETE &&
            reference.has_command && frame.lock_active) {
            expect(baseline.record_backend_completed_command(frame.sequence,
                       frame.control_at + std::chrono::microseconds(100),
                       reference.command.dx_counts, reference.command.dy_counts),
                   context + " 基础对照只确认自身实际请求");
        }
    }
    AimResult process(std::uint64_t sequence, double seconds, float position,
                      float error, const std::string& context,
                      float orthogonal_position=160.0f, float orthogonal_error=0.0f,
                      bool lock_active=true) {
        AimResult result = PredictionTimingDriver::process(sequence,seconds,position,error,
            context,orthogonal_position,orthogonal_error,lock_active);
        AimFrame frame = make_input(sequence,seconds,position,error,orthogonal_position,orthogonal_error);
        frame.lock_active=lock_active;
        check_y(frame,result,context);
        return result;
    }
    AimResult process_missing(std::uint64_t sequence,double seconds,float position,
                              float error,const std::string& context) {
        AimResult result=PredictionTimingDriver::process_missing(sequence,seconds,position,error,context);
        AimFrame frame=make_input(sequence,seconds,position,error,160.0f,0.0f);
        frame.detections.clear();
        check_y(frame,result,context);
        return result;
    }
    void reset_epoch(std::chrono::steady_clock::time_point at) {
        PredictionTimingDriver::reset_epoch(at);
        baseline.reset();
    }
    FixedCameraPredictionAim baseline;
};

void test_delayed_prediction_reentry_uses_elapsed_time() {
    constexpr double kFirstMotionStartSeconds = 0.20;
    constexpr double kFirstMotionEndSeconds = 1.00;
    constexpr double kSecondMotionStartSeconds = 2.40;
    constexpr double kTraceEndSeconds = 3.20;
    constexpr double kReentrySeconds = 0.040;
    constexpr double kSlowestSampleSeconds =
        1.0 / kPredictionTimingCadences.front();
    constexpr float kAxisVelocityPixelsPerSecond = 80.0f;

    struct Trace {
        double first_latency_seconds = -1.0;
        double second_latency_seconds = -1.0;
        int rising_edges = 0;
        int stable_release_samples = 0;
    };

    const auto run_case = [&](bool vertical, double cadence) {
        YSourceTimingDriver driver(
            prediction_timing_axis(vertical),
            PredictionTimingDelay::ENABLED);
        const int sample_count = static_cast<int>(
            std::llround(kTraceEndSeconds * cadence));
        Trace trace;
        bool previous_axis_active = false;

        for (int sample = 0; sample <= sample_count; ++sample) {
            const double elapsed_seconds =
                static_cast<double>(sample) / cadence;
            float displacement = 0.0f;
            if (elapsed_seconds >= kSecondMotionStartSeconds) {
                displacement = kAxisVelocityPixelsPerSecond *
                    static_cast<float>(
                        kFirstMotionEndSeconds - kFirstMotionStartSeconds +
                        elapsed_seconds - kSecondMotionStartSeconds);
            } else if (elapsed_seconds >= kFirstMotionEndSeconds) {
                displacement = kAxisVelocityPixelsPerSecond *
                    static_cast<float>(
                        kFirstMotionEndSeconds - kFirstMotionStartSeconds);
            } else if (elapsed_seconds >= kFirstMotionStartSeconds) {
                displacement = kAxisVelocityPixelsPerSecond *
                    static_cast<float>(
                        elapsed_seconds - kFirstMotionStartSeconds);
            }
            const float axis_position = 100.0f + displacement;
            const std::string context = "F3 delay " +
                std::string(vertical ? "Y" : "X") + "@" +
                std::to_string(static_cast<int>(cadence));
            const AimResult result = driver.process(
                static_cast<std::uint64_t>(sample + 1),
                elapsed_seconds, axis_position, 0.0f, context);
            if (!result.has_target) continue;

            const float signed_axis_lead =
                prediction_timing_axis_lead(result, vertical);
            const bool axis_active = result.target.lead_active &&
                signed_axis_lead > 0.01f;
            if (axis_active && !previous_axis_active) {
                ++trace.rising_edges;
                if (elapsed_seconds < kFirstMotionEndSeconds) {
                    if (trace.first_latency_seconds < 0.0) {
                        trace.first_latency_seconds =
                            elapsed_seconds - kFirstMotionStartSeconds;
                    }
                } else if (elapsed_seconds >= kSecondMotionStartSeconds &&
                           trace.second_latency_seconds < 0.0) {
                    trace.second_latency_seconds =
                        elapsed_seconds - kSecondMotionStartSeconds;
                }
            }
            if (elapsed_seconds >= 1.40 &&
                elapsed_seconds < kSecondMotionStartSeconds &&
                !axis_active && std::fabs(signed_axis_lead) <= 0.001f) {
                ++trace.stable_release_samples;
            }
            previous_axis_active = axis_active;
        }
        return trace;
    };

    for (const bool vertical : {false, true}) {
        std::array<Trace, kPredictionTimingCadences.size()> traces{};
        double reentry_delta_min = kTraceEndSeconds;
        double reentry_delta_max = -1.0;
        for (std::size_t index = 0;
             index < kPredictionTimingCadences.size(); ++index) {
            const double cadence = kPredictionTimingCadences[index];
            traces[index] = run_case(vertical, cadence);
            const Trace& trace = traces[index];
            const std::string context =
                std::string(vertical ? "Y" : "X") + "@" +
                std::to_string(static_cast<int>(cadence));
            expect_y_timing_history(vertical, trace.first_latency_seconds >= 0.0 &&
                       trace.second_latency_seconds >= 0.0 &&
                       trace.rising_edges == 2,
                   "F3 delay " + context +
                       " 必须观察两次且仅两次 public rising，首次/二次/边数=" +
                       std::to_string(trace.first_latency_seconds) + "/" +
                       std::to_string(trace.second_latency_seconds) + "/" +
                       std::to_string(trace.rising_edges));
            expect(trace.stable_release_samples >=
                       static_cast<int>(std::floor(0.10 * cadence)),
                   "F3 delay " + context +
                       " 第二段前必须完成 public lead 归零，但不比较 F2 release 时刻");
            const double reentry_delta =
                trace.second_latency_seconds -
                trace.first_latency_seconds;
            const double sample_seconds = 1.0 / cadence;
            // 两段运动起点在每个 cadence 都同相位；首次资格样本自身不累计
            // dt，public rising 还会跨过一次轨迹/观察器采样相位，因此总共
            // 只容纳两个本地 sample；240 Hz 的下界能杀死30ms early
            // mutation。40ms与50ms的精度由 F5 的明确输入事件直接锚定。
            expect_y_timing_history(vertical, reentry_delta >=
                       kReentrySeconds - 2.0 * sample_seconds - 0.001 &&
                       reentry_delta <=
                           kReentrySeconds + sample_seconds + 0.001,
                   "F3 delay " + context +
                       " 首次必须绕过驻留且二次只多40ms，首次/二次/差=" +
                       std::to_string(trace.first_latency_seconds) + "/" +
                       std::to_string(trace.second_latency_seconds) + "/" +
                       std::to_string(reentry_delta));
            reentry_delta_min = std::min(reentry_delta_min, reentry_delta);
            reentry_delta_max = std::max(reentry_delta_max, reentry_delta);
        }
        expect_y_timing_history(vertical, reentry_delta_max - reentry_delta_min <=
                   kSlowestSampleSeconds + 0.001,
               std::string("F3 delay ") + (vertical ? "Y" : "X") +
                   " 第二次相对首次的40ms事件在60/120/240Hz间只能相差一个最慢sample，跨度=" +
                   std::to_string(reentry_delta_max - reentry_delta_min));
    }
}

void test_no_delay_prediction_reentry_uses_submillisecond_capture_time() {
    constexpr float kPositionY = 160.0f;
    struct Trace {
        int activation_sample = -1;
        bool setup_completed = false;
        bool active_before_35_ms = false;
        bool active_at_adjusted_sample = false;
    };

    const auto run_case = [&](int adjusted_sample) {
        PredictionTimingDriver driver(
            PredictionTimingAxis::HORIZONTAL,
            PredictionTimingDelay::DISABLED);
        std::uint64_t sequence = 1;
        long long elapsed_microseconds = 0;
        float position_x = 140.0f;
        const auto step = [&](float delta_x, float axis_error,
                              long long delta_microseconds,
                              const std::string& phase,
                              long long timestamp_adjustment = 0) {
            position_x += delta_x;
            const double elapsed_seconds = static_cast<double>(
                elapsed_microseconds + timestamp_adjustment) / 1000000.0;
            AimResult result = driver.process(
                sequence++, elapsed_seconds, position_x, axis_error,
                "submillisecond no-delay " + phase, kPositionY, 0.0f);
            elapsed_microseconds += delta_microseconds;
            return result;
        };

        AimResult result = step(0.0f, 0.0f, 10000, "initial");
        bool first_activation_seen = false;
        for (int sample = 0;
             sample < 100 && !first_activation_seen; ++sample) {
            result = step(0.2f, 18.0f, 10000, "first lifecycle");
            first_activation_seen = result.target.lead_active;
        }
        bool release_seen = false;
        for (int sample = 0; sample < 20; ++sample) {
            result = step(0.2f, 0.0f, 10000, "centered rearm");
            release_seen = release_seen ||
                (first_activation_seen && !result.target.lead_active);
        }

        Trace trace;
        trace.setup_completed = first_activation_seen && release_seen &&
            !result.target.lead_active;
        for (int sample = 0; sample < 160; ++sample) {
            const long long adjustment = sample == adjusted_sample ? -1 : 0;
            result = step(
                0.01f, 18.0f, 500, "0.5ms boundary", adjustment);
            trace.active_before_35_ms = trace.active_before_35_ms ||
                (sample < 70 && result.target.lead_active);
            if (sample == adjusted_sample) {
                trace.active_at_adjusted_sample = result.target.lead_active;
            }
            if (trace.activation_sample < 0 && result.target.lead_active) {
                trace.activation_sample = sample;
            }
        }
        return trace;
    };

    const Trace exact_boundary = run_case(-1);
    expect(exact_boundary.setup_completed,
           "submillisecond no-delay 夹具必须先完成公开 activation/release/centered rearm");
    expect(!exact_boundary.active_before_35_ms,
           "0.5ms captured_at 样本累计35ms真实时间不得完成40ms no-delay 重入");
    expect(exact_boundary.activation_sample >= 80,
           "0.5ms captured_at 样本必须在原始40ms边界或之后公开重入，sample=" +
               std::to_string(exact_boundary.activation_sample));

    const Trace just_below_boundary =
        run_case(exact_boundary.activation_sample);
    expect(just_below_boundary.setup_completed &&
               !just_below_boundary.active_at_adjusted_sample &&
               just_below_boundary.activation_sample >
                   exact_boundary.activation_sample,
           "同一公开生命周期把边界样本提前1us至39.999ms时不得激活，exact/below=" +
               std::to_string(exact_boundary.activation_sample) + "/" +
               std::to_string(just_below_boundary.activation_sample));
}

void test_no_delay_prediction_rearm_uses_elapsed_time() {
    constexpr double kFirstHoldEndSeconds = 0.55;
    constexpr double kCenteringRampStartSeconds = 0.598;
    constexpr double kCenteredStartSeconds = 0.60;
    constexpr double kBoundaryRampSeconds =
        kCenteredStartSeconds - kCenteringRampStartSeconds;
    constexpr float kAxisVelocityPixelsPerSecond = 20.0f;
    constexpr float kEnteredErrorPixels = 18.0f;

    struct Trace {
        bool first_built = false;
        bool released_before_centered = false;
        bool active_during_centered = false;
        bool second_built = false;
        int rising_edges = 0;
    };

    const auto run_case = [&](bool vertical, double cadence,
                              double centered_seconds) {
        YSourceTimingDriver driver(
            prediction_timing_axis(vertical),
            PredictionTimingDelay::DISABLED);
        const double second_ramp_start =
            kCenteredStartSeconds + centered_seconds;
        const double second_ramp_end =
            second_ramp_start + kBoundaryRampSeconds;
        const double trace_end = second_ramp_end + 0.16;
        Trace trace;
        bool previous_axis_active = false;

        for_each_prediction_timing_sample(
            cadence, trace_end, [&](int sample, double elapsed_seconds) {
            float error_pixels = prediction_timing_first_lifecycle_error(
                elapsed_seconds, kCenteringRampStartSeconds);
            if (elapsed_seconds >= second_ramp_start) {
                error_pixels = prediction_timing_linear_transition(
                    elapsed_seconds, second_ramp_start, second_ramp_end,
                    0.0f, kEnteredErrorPixels);
            }
            const float axis_position = prediction_timing_axis_position(
                elapsed_seconds, kAxisVelocityPixelsPerSecond);
            const std::string context = "F4 no-delay " +
                std::string(vertical ? "Y" : "X") + "@" +
                std::to_string(static_cast<int>(cadence)) + "/" +
                std::to_string(
                    static_cast<int>(centered_seconds * 1000.0)) +
                "ms";
            const AimResult result = driver.process(
                static_cast<std::uint64_t>(sample + 1),
                elapsed_seconds, axis_position, error_pixels, context);
            if (!result.has_target) return;
            const bool axis_active =
                prediction_timing_axis_active(result, vertical);
            if (axis_active && !previous_axis_active) {
                ++trace.rising_edges;
                if (elapsed_seconds < kFirstHoldEndSeconds) {
                    trace.first_built = true;
                } else if (elapsed_seconds >= second_ramp_start) {
                    trace.second_built = true;
                }
            }
            if (trace.first_built && elapsed_seconds <
                    kCenteredStartSeconds + 1.0 / cadence && !axis_active) {
                trace.released_before_centered = true;
            }
            if (elapsed_seconds >= kCenteredStartSeconds &&
                elapsed_seconds < second_ramp_start && axis_active) {
                trace.active_during_centered = true;
            }
            previous_axis_active = axis_active;
        });
        return trace;
    };

    const auto run_loss_interruption_case = [&](bool vertical,
                                                 double cadence) {
        constexpr double kLossStartSeconds = 0.635;
        constexpr double kLossEndSeconds = 0.655;
        constexpr double kSecondRampStartSeconds = 0.700;
        constexpr double kTraceEndSeconds = 0.89;
        YSourceTimingDriver driver(
            prediction_timing_axis(vertical),
            PredictionTimingDelay::DISABLED);
        int rising_edges = 0;
        bool previous_axis_active = false;
        bool predicted_loss_seen = false;
        bool second_built = false;
        bool previous_observed = false;
        bool invalid_source_lead_seen = false;
        double recovered_candidate_at = -1.0;
        double second_activation_at = -1.0;
        for_each_prediction_timing_sample(
            cadence, kTraceEndSeconds,
            [&](int sample, double elapsed_seconds) {
            float error_pixels = prediction_timing_first_lifecycle_error(
                elapsed_seconds, kCenteringRampStartSeconds);
            if (elapsed_seconds >= kSecondRampStartSeconds) {
                error_pixels = prediction_timing_linear_transition(
                    elapsed_seconds, kSecondRampStartSeconds,
                    kSecondRampStartSeconds + kBoundaryRampSeconds,
                    0.0f, kEnteredErrorPixels);
            }
            const float axis_position = prediction_timing_axis_position(
                elapsed_seconds, kAxisVelocityPixelsPerSecond);
            const std::string context = "F4 loss " +
                std::string(vertical ? "Y" : "X") + "@" +
                std::to_string(static_cast<int>(cadence));
            const bool missing = elapsed_seconds >= kLossStartSeconds &&
                elapsed_seconds < kLossEndSeconds;
            const AimResult result = missing
                ? driver.process_missing(
                    static_cast<std::uint64_t>(sample + 1),
                    elapsed_seconds, axis_position, error_pixels, context)
                : driver.process(
                    static_cast<std::uint64_t>(sample + 1),
                    elapsed_seconds, axis_position, error_pixels, context);
            const bool axis_active = result.has_target &&
                prediction_timing_axis_active(result, vertical);
            const bool observed = !missing && result.has_target &&
                !result.target.predicted && result.target.matched_observation_valid;
            const bool restored_pair = observed && previous_observed;
            previous_observed = observed;
            if (elapsed_seconds >= kLossStartSeconds && !restored_pair && axis_active) {
                invalid_source_lead_seen = true;
            }
            // 锚定原输入事件，不读取生产timer或把丢帧前center时间拼入新候选。
            if (restored_pair && elapsed_seconds >= kSecondRampStartSeconds &&
                error_pixels >= kEnteredErrorPixels && recovered_candidate_at < 0.0) {
                recovered_candidate_at = elapsed_seconds;
            }
            if (missing && result.target.predicted) {
                predicted_loss_seen = true;
            }
            if (axis_active && !previous_axis_active) {
                ++rising_edges;
                if (elapsed_seconds >= kSecondRampStartSeconds) {
                    second_built = true;
                    if (second_activation_at < 0.0) second_activation_at = elapsed_seconds;
                }
            }
            previous_axis_active = axis_active;
        });
        return std::tuple<bool, bool, int, bool, double, double>{
            predicted_loss_seen, second_built, rising_edges, invalid_source_lead_seen,
            recovered_candidate_at, second_activation_at};
    };

    for (const bool vertical : {false, true}) {
        for (const double cadence : kPredictionTimingCadences) {
            constexpr double kShortCenteredSeconds = 0.030;
            constexpr double kLongCenteredSeconds = 0.070;
            const Trace short_centered = run_case(
                vertical, cadence, kShortCenteredSeconds);
            const Trace long_centered = run_case(
                vertical, cadence, kLongCenteredSeconds);
            const std::string context =
                std::string(vertical ? "Y" : "X") + "@" +
                std::to_string(static_cast<int>(cadence));
            expect_y_timing_history(vertical, short_centered.first_built &&
                       short_centered.released_before_centered &&
                       !short_centered.active_during_centered &&
                       !short_centered.second_built &&
                       short_centered.rising_edges == 1,
                   "F4 no-delay " + context +
                        " 固定30ms真实窗不得重武装，实际窗=" +
                       std::to_string(kShortCenteredSeconds) +
                       "，first/release/center/second/edges=" +
                       std::to_string(short_centered.first_built) + "/" +
                       std::to_string(
                           short_centered.released_before_centered) + "/" +
                       std::to_string(
                           short_centered.active_during_centered) + "/" +
                       std::to_string(short_centered.second_built) + "/" +
                       std::to_string(short_centered.rising_edges));
            expect_y_timing_history(vertical, long_centered.first_built &&
                       long_centered.released_before_centered &&
                       !long_centered.active_during_centered &&
                       long_centered.second_built &&
                       long_centered.rising_edges == 2,
                   "F4 no-delay " + context +
                        " 固定70ms真实窗必须完成重武装，实际窗=" +
                       std::to_string(kLongCenteredSeconds) +
                       "，first/release/center/second/edges=" +
                       std::to_string(long_centered.first_built) + "/" +
                       std::to_string(
                           long_centered.released_before_centered) + "/" +
                       std::to_string(
                           long_centered.active_during_centered) + "/" +
                       std::to_string(long_centered.second_built) + "/" +
                       std::to_string(long_centered.rising_edges));
            const auto [predicted_loss_seen, loss_second_built,
                        loss_rising_edges, invalid_source_lead_seen,
                        recovered_candidate_at, second_activation_at] =
                run_loss_interruption_case(vertical, cadence);
            expect(predicted_loss_seen, "Y來源迁移仍须确实覆盖predicted缺测");
            if (!vertical) {
                expect(predicted_loss_seen && !invalid_source_lead_seen &&
                           recovered_candidate_at >= 0.0 && loss_second_built &&
                           loss_rising_edges == 2 && second_activation_at >= 0.0 &&
                           second_activation_at - recovered_candidate_at >= 0.040,
                       "F4来源恢复必须以新的真实候选累计40ms后恢复预测，candidate/active/delta=" +
                           std::to_string(recovered_candidate_at) + "/" +
                           std::to_string(second_activation_at) + "/" +
                           std::to_string(second_activation_at-recovered_candidate_at));
                std::cout << "F4_RECOVERY cadence=" << cadence << " candidate=" << recovered_candidate_at
                          << " activation=" << second_activation_at << " delta="
                          << second_activation_at-recovered_candidate_at << '\n';
            }
            // 旧丢帧后永久等待再次居中的前提保留诊断，普通centered边界仍为硬合同。
            expect_y_timing_history(true, predicted_loss_seen && !loss_second_built &&
                       loss_rising_edges == 1,
                   "F4 no-delay " + context +
                       " 短时 predicted loss 必须清空 centered dwell，loss/second/edges=" +
                       std::to_string(predicted_loss_seen) + "/" +
                       std::to_string(loss_second_built) + "/" +
                       std::to_string(loss_rising_edges));
        }
        constexpr double kBeforeRearmBoundarySeconds = 0.049;
        constexpr double kAfterRearmBoundarySeconds = 0.051;
        const Trace before_boundary = run_case(
            vertical, kSubMillisecondPredictionTimingCadence,
            kBeforeRearmBoundarySeconds);
        const Trace after_boundary = run_case(
            vertical, kSubMillisecondPredictionTimingCadence,
            kAfterRearmBoundarySeconds);
        expect_y_timing_history(vertical, before_boundary.first_built &&
                   before_boundary.released_before_centered &&
                   !before_boundary.active_during_centered &&
                   !before_boundary.second_built &&
                   before_boundary.rising_edges == 1,
               std::string("F4 no-delay ") +
                   (vertical ? "Y" : "X") +
                   "@2000 的49ms centered 真实窗不得完成50ms重武装，first/release/center/second/edges=" +
                   std::to_string(before_boundary.first_built) + "/" +
                   std::to_string(
                       before_boundary.released_before_centered) + "/" +
                   std::to_string(before_boundary.active_during_centered) +
                   "/" + std::to_string(before_boundary.second_built) +
                   "/" + std::to_string(before_boundary.rising_edges));
        expect_y_timing_history(vertical, after_boundary.first_built &&
                   after_boundary.released_before_centered &&
                   !after_boundary.active_during_centered &&
                   after_boundary.second_built &&
                   after_boundary.rising_edges == 2,
               std::string("F4 no-delay ") +
                   (vertical ? "Y" : "X") +
                   "@2000 的51ms centered 真实窗必须完成50ms重武装，first/release/center/second/edges=" +
                   std::to_string(after_boundary.first_built) + "/" +
                   std::to_string(
                       after_boundary.released_before_centered) + "/" +
                   std::to_string(after_boundary.active_during_centered) +
                   "/" + std::to_string(after_boundary.second_built) +
                   "/" + std::to_string(after_boundary.rising_edges));
    }
}

void test_no_delay_prediction_reentry_uses_elapsed_time() {
    constexpr double kFirstHoldEndSeconds = 0.55;
    constexpr double kCenteredStartSeconds = 0.60;
    constexpr double kSecondCandidateStartSeconds = 0.72;
    constexpr double kTraceEndSeconds = 0.94;
    constexpr double kReentrySeconds = 0.040;
    constexpr double kSlowestSampleSeconds =
        1.0 / kPredictionTimingCadences.front();
    constexpr float kAxisVelocityPixelsPerSecond = 20.0f;
    constexpr float kEnteredErrorPixels = 18.0f;

    struct Trace {
        double first_activation_seconds = -1.0;
        double second_candidate_event_seconds = -1.0;
        double second_activation_seconds = -1.0;
        int rising_edges = 0;
        bool released_before_second = false;
        bool active_during_centered = false;
        bool reset_first_activation_seen = false;
    };

    const auto run_case = [&](bool vertical, double cadence) {
        YSourceTimingDriver driver(
            prediction_timing_axis(vertical),
            PredictionTimingDelay::DISABLED);
        Trace trace;
        bool previous_axis_active = false;

        const auto error_at = [](double elapsed_seconds) {
            float error_pixels = prediction_timing_first_lifecycle_error(
                elapsed_seconds, kFirstHoldEndSeconds);
            if (elapsed_seconds >= kSecondCandidateStartSeconds) {
                error_pixels = kEnteredErrorPixels;
            }
            return error_pixels;
        };

        for_each_prediction_timing_sample(
            cadence, kTraceEndSeconds,
            [&](int sample, double elapsed_seconds) {
            const float error_pixels = error_at(elapsed_seconds);
            const float axis_position = prediction_timing_axis_position(
                elapsed_seconds, kAxisVelocityPixelsPerSecond);
            const std::string context = "F5 no-delay " +
                std::string(vertical ? "Y" : "X") + "@" +
                std::to_string(static_cast<int>(cadence));
            const AimResult result = driver.process(
                static_cast<std::uint64_t>(sample + 1),
                elapsed_seconds, axis_position, error_pixels, context);
            if (!result.has_target) return;

            if (elapsed_seconds >= kSecondCandidateStartSeconds &&
                trace.second_candidate_event_seconds < 0.0) {
                trace.second_candidate_event_seconds = elapsed_seconds;
            }
            const bool axis_active =
                prediction_timing_axis_active(result, vertical);
            if (axis_active && !previous_axis_active) {
                ++trace.rising_edges;
                if (elapsed_seconds < kSecondCandidateStartSeconds) {
                    if (trace.first_activation_seconds < 0.0) {
                        trace.first_activation_seconds = elapsed_seconds;
                    }
                } else if (trace.second_activation_seconds < 0.0) {
                    trace.second_activation_seconds = elapsed_seconds;
                }
            }
            if (trace.first_activation_seconds >= 0.0 &&
                elapsed_seconds < kSecondCandidateStartSeconds &&
                !axis_active) {
                trace.released_before_second = true;
            }
            if (elapsed_seconds >= kCenteredStartSeconds &&
                elapsed_seconds < kSecondCandidateStartSeconds &&
                axis_active) {
                trace.active_during_centered = true;
            }
            previous_axis_active = axis_active;
        });

        if (!vertical && std::fabs(cadence - 120.0) < 0.001) {
            const auto reset_base =
                driver.base + std::chrono::seconds(2);
            driver.reset_epoch(reset_base);
            AimFrame empty = make_frame(1, reset_base);
            empty.lock_active = true;
            const AimResult empty_result = driver.aim.process(empty);
            expect(!empty_result.has_target && !empty_result.has_command,
                   "F5 no-delay Aim::reset 必须先清除旧目标和旧命令");
            driver.base = reset_base + std::chrono::milliseconds(1);
            const int reset_sample_count = static_cast<int>(
                std::ceil(0.54 * cadence));
            bool reset_observation_seen = false;
            for (int sample = 0;
                 sample <= reset_sample_count &&
                     !trace.reset_first_activation_seen;
                 ++sample) {
                const double elapsed_seconds =
                    static_cast<double>(sample) / cadence;
                const float error_pixels = error_at(elapsed_seconds);
                const float axis_position = prediction_timing_axis_position(
                    elapsed_seconds, kAxisVelocityPixelsPerSecond);
                const AimResult result = driver.process(
                    static_cast<std::uint64_t>(sample + 2),
                    elapsed_seconds, axis_position, error_pixels,
                    "F5 no-delay reset@120");
                if (result.target.lead_active &&
                    result.target.lead_x > 0.001f) {
                    trace.reset_first_activation_seen = true;
                }
                reset_observation_seen =
                    reset_observation_seen || result.has_target;
            }
            expect(reset_observation_seen,
                   "F5 no-delay reset@120 必须重新形成公开观察生命周期");
        }
        return trace;
    };

    for (const bool vertical : {false, true}) {
        double reentry_min = kTraceEndSeconds;
        double reentry_max = -1.0;
        for (const double cadence : kPredictionTimingCadences) {
            const Trace trace = run_case(vertical, cadence);
            const std::string context =
                std::string(vertical ? "Y" : "X") + "@" +
                std::to_string(static_cast<int>(cadence));
            expect_y_timing_history(vertical, trace.first_activation_seconds >= 0.0 &&
                       trace.first_activation_seconds <
                           kFirstHoldEndSeconds,
                   "F5 no-delay " + context +
                       " 首次输入生命周期必须公开激活，active=" +
                       std::to_string(trace.first_activation_seconds));
            expect_y_timing_history(vertical, trace.released_before_second &&
                       !trace.active_during_centered,
                   "F5 no-delay " + context +
                       " 二次进入前必须完成 public release 与 centered 重武装");
            expect_y_timing_history(vertical, trace.second_candidate_event_seconds >= 0.0 &&
                       trace.second_activation_seconds >= 0.0 &&
                       trace.rising_edges == 2,
                   "F5 no-delay " + context +
                       " 必须观察两次且仅两次 public rising，event/active/edges=" +
                       std::to_string(trace.second_candidate_event_seconds) + "/" +
                       std::to_string(trace.second_activation_seconds) + "/" +
                       std::to_string(trace.rising_edges));
            const double reentry_seconds =
                trace.second_activation_seconds -
                trace.second_candidate_event_seconds;
            const double sample_seconds = 1.0 / cadence;
            expect_y_timing_history(vertical, reentry_seconds >= kReentrySeconds &&
                       reentry_seconds <=
                           kReentrySeconds +
                               sample_seconds + 0.001,
                   "F5 no-delay " + context +
                       " 二次明确输入事件后只应等待40ms，实际=" +
                       std::to_string(reentry_seconds));
            reentry_min = std::min(reentry_min, reentry_seconds);
            reentry_max = std::max(reentry_max, reentry_seconds);
            if (!vertical && std::fabs(cadence - 120.0) < 0.001) {
                expect_y_timing_history(vertical, trace.reset_first_activation_seen,
                       "F5 no-delay Aim::reset 后必须恢复全新的首次公开激活");
            }
        }
        expect_y_timing_history(vertical, reentry_max - reentry_min <=
                   kSlowestSampleSeconds + 0.001,
               std::string("F5 no-delay ") + (vertical ? "Y" : "X") +
                   " 二次40ms事件在60/120/240Hz间只能相差一个最慢sample，跨度=" +
                   std::to_string(reentry_max - reentry_min));
    }
}

void test_no_delay_prediction_precomputes_while_unlocked() {
    constexpr double kFirstHoldEndSeconds = 0.55;
    constexpr double kUnlockStartSeconds = 0.56;
    constexpr double kSecondRampStartSeconds = 0.72;
    constexpr double kSecondRampEndSeconds = 0.77;
    constexpr double kRelockSeconds = 0.90;
    constexpr double kTraceEndSeconds = 1.02;

    const auto error_at = [](double elapsed_seconds) {
        float error_pixels = prediction_timing_first_lifecycle_error(
            elapsed_seconds, kFirstHoldEndSeconds);
        if (elapsed_seconds >= kSecondRampStartSeconds) {
            error_pixels = prediction_timing_linear_transition(
                elapsed_seconds, kSecondRampStartSeconds,
                kSecondRampEndSeconds, 0.0f, 18.0f);
        }
        return error_pixels;
    };

    for (const bool vertical : {false, true}) {
        for (const double cadence : kPredictionTimingCadences) {
            YSourceTimingDriver driver(
                prediction_timing_axis(vertical),
                PredictionTimingDelay::DISABLED, 2.0f,
                PredictionTimingCommands::COMPLETE);
            bool first_active_seen = false;
            bool release_seen_while_unlocked = false;
            bool unlocked_candidate_event_seen = false;
            bool unlocked_lead_seen = false;
            bool unlocked_control_seen = false;
            bool unlocked_command_seen = false;
            bool relock_seen = false;
            bool relock_command_seen = false;
            bool relock_continuous = false;
            bool relock_basic_continuous = false;
            std::uint64_t public_track_id = 0;
            const std::string context = "unlock no-delay " +
                std::string(vertical ? "Y" : "X") + "@" +
                std::to_string(static_cast<int>(cadence));

            for_each_prediction_timing_sample(
                cadence, kTraceEndSeconds,
                [&](int sample, double elapsed_seconds) {
                const bool lock_active =
                    elapsed_seconds < kUnlockStartSeconds ||
                    elapsed_seconds >= kRelockSeconds;
                const AimResult result = driver.process(
                        static_cast<std::uint64_t>(sample + 1),
                        elapsed_seconds,
                        prediction_timing_axis_position(elapsed_seconds),
                        error_at(elapsed_seconds), context,
                        160.0f, 0.0f, lock_active);
                if (public_track_id == 0) {
                    public_track_id = result.target.track_id;
                }
                const bool axis_active =
                    prediction_timing_axis_active(result, vertical);
                if (lock_active &&
                    elapsed_seconds < kUnlockStartSeconds && axis_active) {
                    first_active_seen = true;
                }
                if (!lock_active && first_active_seen && !axis_active &&
                    elapsed_seconds < kSecondRampStartSeconds) {
                    release_seen_while_unlocked = true;
                }
                if (!lock_active &&
                    elapsed_seconds >= kSecondRampStartSeconds &&
                    result.has_target && !result.target.predicted) {
                    unlocked_candidate_event_seen = true;
                    unlocked_lead_seen = unlocked_lead_seen || axis_active;
                    unlocked_control_seen = unlocked_control_seen ||
                        result.control.evaluated;
                    unlocked_command_seen = unlocked_command_seen ||
                        result.has_command;
                }
                if (lock_active &&
                    elapsed_seconds >= kRelockSeconds && !relock_seen) {
                    relock_seen = true;
                    relock_basic_continuous = result.target.track_id == public_track_id &&
                        result.has_target && result.control.evaluated;
                    relock_continuous =
                        result.target.track_id == public_track_id &&
                        axis_active && result.control.evaluated;
                }
                if (lock_active && elapsed_seconds > kRelockSeconds) {
                    expect(result.has_target && result.target.track_id == public_track_id &&
                               result.control.evaluated,
                           context + " 重锁过渡必须继续同轨迹和控制计算");
                    relock_command_seen = relock_command_seen || result.has_command;
                }
            });

            expect(relock_command_seen,
                   context + " 重锁有效过渡后必须恢复非零命令，不能永久停发");
            expect(unlocked_candidate_event_seen && unlocked_control_seen && unlocked_command_seen && relock_seen && relock_basic_continuous, "无Y提前仍保留松键处理及重锁同身份控制请求");
            expect_y_timing_history(vertical, first_active_seen && release_seen_while_unlocked &&
                       unlocked_candidate_event_seen && unlocked_lead_seen &&
                       unlocked_control_seen && unlocked_command_seen &&
                       relock_seen && relock_continuous,
                   context +
                       " 解锁期间必须继续同一Track的centered/candidate/lead/control/command预计算，重锁首帧延续轨迹与计算并允许零命令，first/release/event/lead/control/cmd/relock=" +
                       std::to_string(first_active_seen) + "/" +
                       std::to_string(release_seen_while_unlocked) + "/" +
                       std::to_string(unlocked_candidate_event_seen) + "/" +
                       std::to_string(unlocked_lead_seen) + "/" +
                       std::to_string(unlocked_control_seen) + "/" +
                       std::to_string(unlocked_command_seen) + "/" +
                       std::to_string(relock_continuous));
        }
    }
}

void test_prediction_reentry_requires_one_continuous_direction() {
    constexpr double kReentrySeconds = 0.040;

    struct NoDelayDirectionTrace {
        bool positive_motion_seen = false;
        bool negative_motion_seen = false;
        bool orthogonal_positive_seen = false;
        bool orthogonal_negative_seen = false;
        bool active_before_negative_dwell = false;
        int rising_edges = 0;
        double second_activation_seconds = -1.0;
        float second_activation_lead = 0.0f;
    };

    const auto run_no_delay_case = [&](bool vertical, double cadence) {
        constexpr double kInputReverseSeconds = 0.76;
        constexpr double kSecondCandidateStartSeconds = 0.72;
        constexpr double kErrorReverseStartSeconds = 0.82;
        constexpr double kErrorReverseEndSeconds = 0.86;
        constexpr double kTraceEndSeconds = 1.00;
        constexpr float kForwardPixelsPerSecond = 20.0f;
        constexpr float kReversePixelsPerSecond = 400.0f;
        const auto axis_position_at = [=](double elapsed_seconds) {
            const double forward_seconds = std::min(
                elapsed_seconds, kInputReverseSeconds);
            const double reverse_seconds = std::max(
                0.0, elapsed_seconds - kInputReverseSeconds);
            return 140.0f +
                kForwardPixelsPerSecond *
                    static_cast<float>(forward_seconds) -
                kReversePixelsPerSecond *
                    static_cast<float>(reverse_seconds);
        };
        const auto orthogonal_position_at = [](double elapsed_seconds) {
            return prediction_timing_triangle_position(
                elapsed_seconds, 0.64, 160.0f, 0.030, 15.0f);
        };

        YSourceTimingDriver driver(
            prediction_timing_axis(vertical),
            PredictionTimingDelay::DISABLED);
        NoDelayDirectionTrace trace;
        bool previous_active = false;
        double first_negative_motion_seconds = -1.0;
        for_each_prediction_timing_sample(
            cadence, kTraceEndSeconds,
            [&](int sample, double elapsed_seconds) {
            float error_pixels = prediction_timing_first_lifecycle_error(
                elapsed_seconds, 0.598);
            if (elapsed_seconds >= kErrorReverseEndSeconds) {
                error_pixels = -18.0f;
            } else if (elapsed_seconds >= kErrorReverseStartSeconds) {
                error_pixels = prediction_timing_linear_transition(
                    elapsed_seconds, kErrorReverseStartSeconds,
                    kErrorReverseEndSeconds, 18.0f, -18.0f);
            } else if (elapsed_seconds >= kSecondCandidateStartSeconds) {
                error_pixels = prediction_timing_linear_transition(
                    elapsed_seconds, kSecondCandidateStartSeconds,
                    kSecondCandidateStartSeconds + 0.020,
                    0.0f, 18.0f);
            }
            const std::string context = "direction no-delay " +
                std::string(vertical ? "Y" : "X") + "@" +
                std::to_string(static_cast<int>(cadence));
            const AimResult result = driver.process(
                static_cast<std::uint64_t>(sample + 1), elapsed_seconds,
                axis_position_at(elapsed_seconds), error_pixels, context,
                orthogonal_position_at(elapsed_seconds));
            const float axis_velocity = vertical
                ? result.target.velocity_y : result.target.velocity_x;
            const float orthogonal_velocity = vertical
                ? result.target.velocity_x : result.target.velocity_y;
            if (elapsed_seconds >= kSecondCandidateStartSeconds) {
                trace.positive_motion_seen =
                    trace.positive_motion_seen ||
                    axis_velocity > 0.001f;
                trace.negative_motion_seen =
                    trace.negative_motion_seen ||
                    axis_velocity < -0.001f;
                if (axis_velocity < -0.001f &&
                    first_negative_motion_seconds < 0.0) {
                    first_negative_motion_seconds = elapsed_seconds;
                }
                trace.orthogonal_positive_seen =
                    trace.orthogonal_positive_seen ||
                    orthogonal_velocity > 0.001f;
                trace.orthogonal_negative_seen =
                    trace.orthogonal_negative_seen ||
                    orthogonal_velocity < -0.001f;
            }
            const bool active = result.target.lead_active &&
                std::fabs(prediction_timing_axis_lead(result, vertical)) >
                    0.001f;
            if (active && !previous_active) {
                ++trace.rising_edges;
                if (elapsed_seconds >= kSecondCandidateStartSeconds) {
                    trace.second_activation_seconds = elapsed_seconds;
                    trace.second_activation_lead =
                        prediction_timing_axis_lead(result, vertical);
                }
            }
            if (active && first_negative_motion_seconds >= 0.0 &&
                elapsed_seconds >= first_negative_motion_seconds &&
                elapsed_seconds <
                    first_negative_motion_seconds + kReentrySeconds) {
                trace.active_before_negative_dwell = true;
            }
            previous_active = active;
        });
        return trace;
    };

    struct DelayDirectionTrace {
        double first_activation_seconds = -1.0;
        double first_release_seconds = -1.0;
        double final_activation_seconds = -1.0;
        int oscillation_rising_edges = 0;
        int observed_direction_switches = 0;
        bool positive_velocity_seen = false;
        bool negative_velocity_seen = false;
        bool orthogonal_positive_seen = false;
        bool orthogonal_negative_seen = false;
        bool active_during_oscillation = false;
    };

    const auto run_delay_case = [&](bool vertical, double cadence) {
        constexpr double kMotionStartSeconds = 0.20;
        constexpr double kOscillationStartSeconds = 1.20;
        constexpr double kOscillationEndSeconds = 2.045;
        constexpr double kNegativeSegmentSeconds = 0.035;
        constexpr double kPositiveSegmentSeconds = 0.030;
        constexpr double kOscillationPeriodSeconds =
            kNegativeSegmentSeconds + kPositiveSegmentSeconds;
        constexpr double kTraceEndSeconds = 2.50;
        constexpr float kInitialVelocityPixelsPerSecond = 80.0f;
        constexpr float kNegativeVelocityPixelsPerSecond = -600.0f;
        constexpr float kPositiveVelocityPixelsPerSecond = 650.0f;
        constexpr float kFinalVelocityPixelsPerSecond = 80.0f;
        constexpr float kInitialPosition = 100.0f;
        const float position_at_oscillation_start =
            kInitialPosition + kInitialVelocityPixelsPerSecond *
                static_cast<float>(
                    kOscillationStartSeconds - kMotionStartSeconds);
        const float displacement_per_cycle =
            kNegativeVelocityPixelsPerSecond *
                static_cast<float>(kNegativeSegmentSeconds) +
            kPositiveVelocityPixelsPerSecond *
                static_cast<float>(kPositiveSegmentSeconds);
        const int oscillation_cycle_count = static_cast<int>(
            std::llround(
                (kOscillationEndSeconds - kOscillationStartSeconds) /
                kOscillationPeriodSeconds));
        const float position_at_oscillation_end =
            position_at_oscillation_start +
            displacement_per_cycle *
                static_cast<float>(oscillation_cycle_count);
        const auto trajectory = [&](double elapsed_seconds) {
            if (elapsed_seconds < kMotionStartSeconds) {
                return kInitialPosition;
            }
            if (elapsed_seconds < kOscillationStartSeconds) {
                const float duration = static_cast<float>(
                    elapsed_seconds - kMotionStartSeconds);
                return kInitialPosition +
                    kInitialVelocityPixelsPerSecond * duration;
            }
            if (elapsed_seconds < kOscillationEndSeconds) {
                const double local_seconds =
                    elapsed_seconds - kOscillationStartSeconds;
                const int completed_cycles = static_cast<int>(
                    std::floor(
                        local_seconds / kOscillationPeriodSeconds));
                const double cycle_seconds = local_seconds -
                    completed_cycles * kOscillationPeriodSeconds;
                const bool negative_segment =
                    cycle_seconds < kNegativeSegmentSeconds;
                const float segment_displacement = negative_segment
                    ? kNegativeVelocityPixelsPerSecond *
                        static_cast<float>(cycle_seconds)
                    : kNegativeVelocityPixelsPerSecond *
                            static_cast<float>(kNegativeSegmentSeconds) +
                        kPositiveVelocityPixelsPerSecond *
                            static_cast<float>(
                                cycle_seconds - kNegativeSegmentSeconds);
                return position_at_oscillation_start +
                    displacement_per_cycle *
                        static_cast<float>(completed_cycles) +
                    segment_displacement;
            }
            return position_at_oscillation_end +
                kFinalVelocityPixelsPerSecond *
                    static_cast<float>(
                        elapsed_seconds - kOscillationEndSeconds);
        };
        const auto orthogonal_position_at = [=](double elapsed_seconds) {
            constexpr double kHalfPeriodSeconds = 0.030;
            constexpr float kNoiseVelocityPixelsPerSecond = 9.0f;
            const double noise_start_seconds =
                kOscillationEndSeconds - kHalfPeriodSeconds;
            return prediction_timing_triangle_position(
                elapsed_seconds, noise_start_seconds, 160.0f,
                kHalfPeriodSeconds, kNoiseVelocityPixelsPerSecond);
        };

        YSourceTimingDriver driver(
            prediction_timing_axis(vertical),
            PredictionTimingDelay::ENABLED);
        DelayDirectionTrace trace;
        bool previous_lead_active = false;
        int previous_observed_direction = 0;
        const int sample_count = static_cast<int>(
            std::ceil(kTraceEndSeconds * cadence));
        for (int sample = 0; sample <= sample_count; ++sample) {
            const double elapsed_seconds =
                static_cast<double>(sample) / cadence;
            const float axis_position = trajectory(elapsed_seconds);
            constexpr float kFixedControlCenter = 170.0f;
            const float axis_error = axis_position - kFixedControlCenter;
            const float orthogonal_position =
                orthogonal_position_at(elapsed_seconds);
            const std::string context = "direction delay " +
                std::string(vertical ? "Y" : "X") + "@" +
                std::to_string(static_cast<int>(cadence));
            const AimResult result = driver.process(
                static_cast<std::uint64_t>(sample + 1), elapsed_seconds,
                axis_position, axis_error, context, orthogonal_position,
                orthogonal_position - 160.0f);
            const bool lead_active = result.target.lead_active;
            const float axis_velocity = vertical
                ? result.target.velocity_y : result.target.velocity_x;
            const float orthogonal_velocity = vertical
                ? result.target.velocity_x : result.target.velocity_y;
            if (elapsed_seconds >= kOscillationEndSeconds) {
                trace.orthogonal_positive_seen =
                    trace.orthogonal_positive_seen ||
                    orthogonal_velocity > 0.001f;
                trace.orthogonal_negative_seen =
                    trace.orthogonal_negative_seen ||
                    orthogonal_velocity < -0.001f;
            }
            if (lead_active && !previous_lead_active) {
                if (trace.first_activation_seconds < 0.0) {
                    trace.first_activation_seconds = elapsed_seconds;
                } else if (elapsed_seconds < kOscillationEndSeconds) {
                    ++trace.oscillation_rising_edges;
                } else if (trace.final_activation_seconds < 0.0) {
                    trace.final_activation_seconds = elapsed_seconds;
                }
            }
            if (previous_lead_active && !lead_active &&
                trace.first_activation_seconds >= 0.0 &&
                trace.first_release_seconds < 0.0) {
                trace.first_release_seconds = elapsed_seconds;
            }
            if (elapsed_seconds >= kOscillationStartSeconds &&
                elapsed_seconds < kOscillationEndSeconds &&
                (vertical || trace.first_release_seconds >= 0.0)) {
                trace.active_during_oscillation =
                    trace.active_during_oscillation || lead_active;
                const int observed_direction = axis_velocity < -0.001f
                    ? -1 : axis_velocity > 0.001f ? 1 : 0;
                trace.negative_velocity_seen =
                    trace.negative_velocity_seen || observed_direction < 0;
                trace.positive_velocity_seen =
                    trace.positive_velocity_seen || observed_direction > 0;
                if (observed_direction != 0 &&
                    previous_observed_direction != 0 &&
                    observed_direction != previous_observed_direction) {
                    ++trace.observed_direction_switches;
                }
                if (observed_direction != 0) {
                    previous_observed_direction = observed_direction;
                }
            }
            previous_lead_active = lead_active;
        }
        return trace;
    };

    for (const bool vertical : {false, true}) {
        for (const double cadence : kPredictionTimingCadences) {
            const std::string context =
                std::string(vertical ? "Y" : "X") + "@" +
                std::to_string(static_cast<int>(cadence));
            const NoDelayDirectionTrace no_delay_trace =
                run_no_delay_case(vertical, cadence);
            expect(no_delay_trace.positive_motion_seen && no_delay_trace.negative_motion_seen && no_delay_trace.orthogonal_positive_seen && no_delay_trace.orthogonal_negative_seen, "方向夹具仍覆盖主轴及正交双向真实观测");
            expect_y_timing_history(vertical, no_delay_trace.positive_motion_seen &&
                       no_delay_trace.negative_motion_seen &&
                       no_delay_trace.orthogonal_positive_seen &&
                       no_delay_trace.orthogonal_negative_seen &&
                       !no_delay_trace.active_before_negative_dwell &&
                       no_delay_trace.rising_edges == 2 &&
                       no_delay_trace.second_activation_seconds >= 0.0 &&
                       no_delay_trace.second_activation_lead < -0.001f,
                   "direction no-delay " + context +
                       " 正/反候选不得拼接，pos/neg/orth+/orth-/early/edges/at/lead=" +
                        std::to_string(
                           no_delay_trace.positive_motion_seen) + "/" +
                       std::to_string(
                           no_delay_trace.negative_motion_seen) + "/" +
                       std::to_string(
                           no_delay_trace.orthogonal_positive_seen) + "/" +
                       std::to_string(
                           no_delay_trace.orthogonal_negative_seen) + "/" +
                       std::to_string(
                           no_delay_trace.active_before_negative_dwell) + "/" +
                       std::to_string(no_delay_trace.rising_edges) + "/" +
                       std::to_string(
                           no_delay_trace.second_activation_seconds) + "/" +
                       std::to_string(
                           no_delay_trace.second_activation_lead));

            const DelayDirectionTrace delay_trace =
                run_delay_case(vertical, cadence);
            expect(delay_trace.positive_velocity_seen && delay_trace.negative_velocity_seen && delay_trace.orthogonal_positive_seen && delay_trace.orthogonal_negative_seen && delay_trace.observed_direction_switches >= 4, "delay方向夹具仍保留原观测正反切换覆盖");
            expect_y_timing_history(vertical, delay_trace.first_activation_seconds >= 0.0 &&
                       delay_trace.first_activation_seconds < 1.20 &&
                       delay_trace.first_release_seconds >= 1.20 &&
                       delay_trace.first_release_seconds < 2.045 &&
                       delay_trace.positive_velocity_seen &&
                       delay_trace.negative_velocity_seen &&
                       delay_trace.orthogonal_positive_seen &&
                       delay_trace.orthogonal_negative_seen &&
                       delay_trace.observed_direction_switches >= 4 &&
                       !delay_trace.active_during_oscillation &&
                       delay_trace.oscillation_rising_edges == 0 &&
                       delay_trace.final_activation_seconds >= 2.045,
                   "direction delay " + context +
                       " 固定连续振荡不得拼接方向，first/release/switch/orth+/orth-/active/edges/final=" +
                       std::to_string(
                           delay_trace.first_activation_seconds) + "/" +
                       std::to_string(delay_trace.first_release_seconds) +
                       "/" +
                       std::to_string(
                           delay_trace.observed_direction_switches) + "/" +
                       std::to_string(
                           delay_trace.orthogonal_positive_seen) + "/" +
                       std::to_string(
                           delay_trace.orthogonal_negative_seen) + "/" +
                       std::to_string(
                           delay_trace.active_during_oscillation) + "/" +
                       std::to_string(
                           delay_trace.oscillation_rising_edges) + "/" +
                       std::to_string(
                           delay_trace.final_activation_seconds));
        }
    }
}

struct DelayedPredictionReentrySetup {
    AimResult result;
    bool first_activation_seen = false;
    bool release_seen = false;
};

template <typename Step>
DelayedPredictionReentrySetup prepare_delayed_prediction_reentry(
        Step& step) {
    DelayedPredictionReentrySetup setup;
    setup.result = step(0.0f, "initial");
    for (int sample = 0;
         sample < 100 && !setup.first_activation_seen; ++sample) {
        setup.result = step(0.8f, "first lifecycle");
        setup.first_activation_seen = setup.result.target.lead_active;
    }
    for (int sample = 0; sample < 80 && !setup.release_seen; ++sample) {
        setup.result = step(-2.0f, "reversal release");
        setup.release_seen = setup.first_activation_seen &&
            !setup.result.target.lead_active;
    }
    setup.result = step(0.0f, "candidate reset one");
    setup.result = step(0.0f, "candidate reset two");
    return setup;
}

void test_delayed_prediction_reentry_keeps_one_axis_witness() {
    PredictionTimingDriver driver(PredictionTimingAxis::HORIZONTAL, PredictionTimingDelay::ENABLED);
    std::uint64_t sequence=1; double elapsed=0; float x=100,y=120;
    AimResult previous{}; bool have_previous=false;
    const auto step=[&](float dx,float dy,const char* phase) {
        x+=dx;y+=dy;auto r=driver.process(sequence++,elapsed,x,0,phase,y,0);elapsed+=.010;
        if(have_previous) {
            const float diagonal=std::hypot(r.target.x2-r.target.x1,r.target.y2-r.target.y1);
            expect(std::hypot(r.target.lead_x-previous.target.lead_x,r.target.lead_y-previous.target.lead_y)<=diagonal*1.5f*.010f+.001f,
                "来源资格与公开幅度分离仍必须遵守原总offset slew");
        }
        expect(std::fabs(r.target.lead_y)<=.001f,"无独立Y来源不得因X或XY资格生成Y预测");
        previous=r;have_previous=true;return r;
    };
    auto r=step(0,0,"initial");bool activated=false;
    for(int i=0;i<100 && !activated;++i){r=step(.8f,.8f,"initial witness");activated=r.target.lead_active;}
    expect(activated,"时间见证回归必须先建立实际X提前");
    // Exactly 30ms without translation is shorter than the unchanged 50ms release.
    for(int i=0;i<3;++i)r=step(0,0,"30ms pause");
    for(int i=0;i<6;++i)r=step(2,2,"same lifecycle resume");
    for(int i=0;i<3;++i)r=step(2,0,"X only");
    r=step(2,2,"XY bridge");
    float prior=std::fabs(r.target.lead_x);
    for(int i=0;i<20;++i){r=step(0,2,"Y only no X evidence");
        expect(std::fabs(r.target.lead_x)<=prior+.001f,"失去X平移证据后旧X offset只能单调回收，不得因Y证据重新增长");
        prior=std::fabs(r.target.lead_x);
    }
    expect(prior<=.001f,"仅Y运动时旧X offset必须完成回收");
    // Continue true zero geometry beyond the original 50ms release, independently
    // of whether the public amplitude became zero earlier.
    for(int i=0;i<6;++i)r=step(0,0,"60ms true qualification exit");
    expect(!r.target.lead_active,"超过原50ms退出且offset已归零后不得保留公开lead");
    for(int i=0;i<3;++i){r=step(2,0,"fresh X before40ms");
        expect(!r.target.lead_active,"真正退出后的新X候选未满原40ms不得重入");}
    bool reentered=false;
    for(int i=0;i<100 && !reentered;++i){r=step(2,0,"fresh X completes witness");reentered=r.target.lead_active;}
    expect(reentered,"真正退出后持续独立X见证必须最终重新建立预测");
}

void test_delayed_prediction_candidate_clears_on_predicted_loss() {
    constexpr float kPositionY = 160.0f;
    struct Trace {
        int activation_sample = -1;
        bool first_activation_seen = false;
        bool release_seen = false;
        bool loss_contract_seen = false;
        int activation_at_original_cutoff = -1;
    };

    const auto run_case = [&](int loss_sample) {
        PredictionTimingDriver driver(
            PredictionTimingAxis::HORIZONTAL,
            PredictionTimingDelay::ENABLED);
        driver.config.prediction_establishment_ms = 150.0f;
        driver.aim = FixedCameraPredictionAim(driver.config);
        std::uint64_t sequence = 1;
        double elapsed_seconds = 0.0;
        float position_x = 100.0f;
        const auto step = [&](float delta_x, const std::string& phase) {
            position_x += delta_x;
            AimResult result = driver.process(
                sequence++, elapsed_seconds, position_x, 0.0f,
                "delay loss " + phase, kPositionY, 0.0f);
            elapsed_seconds += 0.010;
            return result;
        };

        Trace trace;
        DelayedPredictionReentrySetup setup =
            prepare_delayed_prediction_reentry(step);
        trace.first_activation_seen = setup.first_activation_seen;
        trace.release_seen = setup.release_seen;
        AimResult result = std::move(setup.result);
        const std::uint64_t original_track_id = result.target.track_id;

        // 一帧缺测后：首个真实pair锚 + 已有150ms来源资格 + 已有40ms重入。
        // 多保留一帧离散端点；只延续原10ms运动输入，不插sleep或改阈值。
        const int recovery_samples = loss_sample < 0 ? 30 : std::max(30,
            loss_sample + 1 + static_cast<int>(std::ceil((0.150 + 0.040) / 0.010)) + 2);
        for (int sample = 0; sample < recovery_samples; ++sample) {
            position_x -= 2.0f;
            if (sample == loss_sample) {
                result = driver.process_missing(
                    sequence++, elapsed_seconds, position_x, 0.0f,
                    "delay loss interruption");
                trace.loss_contract_seen =
                    result.has_target &&
                    result.target.track_id == original_track_id &&
                    result.target.predicted &&
                    !result.target.lead_active;
            } else {
                result = driver.process(
                    sequence++, elapsed_seconds, position_x, 0.0f,
                    "delay loss candidate", kPositionY, 0.0f);
            }
            if (sample != loss_sample) {
                expect(result.has_target && result.target.track_id == original_track_id &&
                           !result.target.predicted,
                       "恢复持续输入必须保持原identity且为真实观察");
            }
            elapsed_seconds += 0.010;
            if (trace.activation_sample < 0 && result.has_target &&
                result.target.lead_active) {
                trace.activation_sample = sample;
            }
            if (sample == 29) trace.activation_at_original_cutoff = trace.activation_sample;
        }
        return trace;
    };

    const Trace baseline = run_case(-1);
    expect(baseline.first_activation_seen && baseline.release_seen &&
               baseline.activation_sample >= 2,
           "delay loss 无中断基准必须完成 activation/release/reentry，activation=" +
               std::to_string(baseline.activation_sample));
    const int loss_sample = std::max(1, baseline.activation_sample - 1);
    const Trace interrupted = run_case(loss_sample);
    expect(interrupted.first_activation_seen && interrupted.release_seen &&
               interrupted.loss_contract_seen,
           "delay candidate 边界前的短时 loss 必须保留 Track identity、公开 predicted 且关闭 lead");
    expect(interrupted.activation_at_original_cutoff < 0,
           "保留原30帧截断证据：恢复来源资格不足时不得提前激活");
    std::cout << "baseline/loss/restored/cutoff30=" << baseline.activation_sample << "/" << loss_sample << "/" << interrupted.activation_sample << "/" << interrupted.activation_at_original_cutoff << '\n';
    expect(interrupted.activation_sample >= loss_sample + 5,
           "predicted loss 后恢复真实观察必须重新等待完整40ms，不得继承中断前候选，baseline/loss/restored=" +
               std::to_string(baseline.activation_sample) + "/" +
               std::to_string(loss_sample) + "/" +
               std::to_string(interrupted.activation_sample));
}

void test_delayed_prediction_candidate_clears_on_identity_switch() {
    PredictionTimingDriver driver(
        PredictionTimingAxis::HORIZONTAL,
        PredictionTimingDelay::ENABLED);
    driver.config.prediction_establishment_ms = 150.0f;
    driver.aim = FixedCameraPredictionAim(driver.config);
    std::uint64_t sequence = 1;
    double elapsed_seconds = 0.0;
    float selected_position_x = 100.0f;
    constexpr float kPositionY = 160.0f;
    const auto step_selected = [&](float delta_x,
                                   const std::string& phase) {
        selected_position_x += delta_x;
        AimResult result = driver.process(
            sequence++, elapsed_seconds, selected_position_x, 0.0f,
            "identity switch " + phase, kPositionY, 0.0f);
        elapsed_seconds += 0.010;
        return result;
    };

    DelayedPredictionReentrySetup setup =
        prepare_delayed_prediction_reentry(step_selected);
    AimResult result = std::move(setup.result);
    for (int sample = 0; sample < 9; ++sample) {
        result = step_selected(-2.0f, "partial candidate");
    }
    const std::uint64_t original_track_id = result.target.track_id;
    expect(setup.first_activation_seen && setup.release_seen &&
               !result.target.lead_active,
           "identity switch 夹具必须从 A 的未满40ms delay candidate 开始");

    FixedCameraPredictionAim fresh(driver.config);
    float distinct_position_x = 220.0f;
    bool identity_switched = false;
    bool differs_from_fresh_lifecycle = false;
    int switch_sample = -1;
    for (int sample = 0; sample < 8; ++sample) {
        selected_position_x -= 2.0f;
        distinct_position_x -= 2.0f;
        AimFrame switched_frame = make_frame(
            sequence,
            driver.base + std::chrono::microseconds(
                static_cast<long long>(
                    std::llround(elapsed_seconds * 1000000.0))));
        switched_frame.control_at = switched_frame.captured_at +
            std::chrono::milliseconds(1);
        switched_frame.control_center_x = distinct_position_x;
        switched_frame.control_center_y = kPositionY;
        switched_frame.lock_active = true;
        switched_frame.detections = {
            body_box(selected_position_x, kPositionY, 40.0f, 80.0f),
            body_box(distinct_position_x, kPositionY, 40.0f, 80.0f)};
        const AimResult switched_result = driver.aim.process(switched_frame);

        AimFrame fresh_frame = switched_frame;
        fresh_frame.detections = {
            body_box(distinct_position_x, kPositionY, 40.0f, 80.0f)};
        const AimResult fresh_result = fresh.process(fresh_frame);
        expect(switched_result.status == AimStatus::SUCCESS &&
                   switched_result.has_target &&
                   fresh_result.status == AimStatus::SUCCESS &&
                   fresh_result.has_target,
               "identity switch 双目标与独立 B 对照必须逐帧命中 Aim::process");
        if (switched_result.target.track_id != original_track_id) {
            if (!identity_switched) switch_sample = sample;
            identity_switched = true;
            differs_from_fresh_lifecycle =
                differs_from_fresh_lifecycle ||
                switched_result.target.predicted !=
                    fresh_result.target.predicted ||
                switched_result.target.lead_active !=
                    fresh_result.target.lead_active ||
                std::fabs(switched_result.target.lead_x -
                          fresh_result.target.lead_x) > 0.000001f ||
                std::fabs(switched_result.target.lead_y -
                          fresh_result.target.lead_y) > 0.000001f;
        }
        ++sequence;
        elapsed_seconds += 0.010;
    }
    expect(identity_switched && switch_sample >= 0 &&
               !differs_from_fresh_lifecycle,
           "真实 Track identity switch 后必须与只接收 B 的全新实例共享公开 prediction 生命周期，switched/sample/diff=" +
               std::to_string(identity_switched) + "/" +
               std::to_string(switch_sample) + "/" +
               std::to_string(differs_from_fresh_lifecycle));
}

void test_delayed_prediction_candidate_reset_matches_fresh_instance() {
    PredictionTimingDriver reset_driver(
        PredictionTimingAxis::HORIZONTAL,
        PredictionTimingDelay::ENABLED);
    std::uint64_t sequence = 1;
    double elapsed_seconds = 0.0;
    float position_x = 100.0f;
    constexpr float kPositionY = 160.0f;
    const auto step = [&](float delta_x, const std::string& phase) {
        position_x += delta_x;
        AimResult result = reset_driver.process(
            sequence++, elapsed_seconds, position_x, 0.0f,
            "delay reset " + phase, kPositionY, 0.0f);
        elapsed_seconds += 0.010;
        return result;
    };

    DelayedPredictionReentrySetup setup =
        prepare_delayed_prediction_reentry(step);
    AimResult result = std::move(setup.result);
    for (int sample = 0; sample < 4; ++sample) {
        result = step(-2.0f, "partial candidate");
    }
    expect(setup.first_activation_seen && setup.release_seen &&
               !result.target.lead_active,
           "delay reset 夹具必须在未满40ms的候选中调用 Aim::reset");

    const auto reset_base = reset_driver.base + std::chrono::seconds(2);
    reset_driver.reset_epoch(reset_base);
    PredictionTimingDriver fresh_driver(
        PredictionTimingAxis::HORIZONTAL,
        PredictionTimingDelay::ENABLED);
    fresh_driver.base = reset_base;
    sequence = 1;
    elapsed_seconds = 0.0;
    position_x = 100.0f;
    for (int sample = 0; sample < 80; ++sample) {
        position_x += 0.8f;
        const AimResult after_reset = reset_driver.process(
                sequence, elapsed_seconds, position_x, 0.0f,
                "delay reset restarted", kPositionY, 0.0f);
        const AimResult fresh = fresh_driver.process(
            sequence, elapsed_seconds, position_x, 0.0f,
            "delay reset fresh", kPositionY, 0.0f);
        expect(after_reset.has_target == fresh.has_target &&
                   after_reset.target.track_id == fresh.target.track_id &&
                   after_reset.target.predicted == fresh.target.predicted &&
                   after_reset.target.lead_active ==
                       fresh.target.lead_active &&
                   std::fabs(after_reset.target.lead_x -
                             fresh.target.lead_x) <= 0.000001f &&
                   std::fabs(after_reset.target.lead_y -
                             fresh.target.lead_y) <= 0.000001f,
               "delay candidate 中 Aim::reset 后必须与全新实例逐帧等价，sample=" +
                   std::to_string(sample));
        ++sequence;
        elapsed_seconds += 0.010;
    }
}

void test_closed_loop_view_feedback_converges_without_limit_cycle() {
    AimConfig config;
    config.enable_prediction = true;
    config.max_prediction_lead_percent = 35.0f;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.75f;
    config.smoothing = 0.45f;
    config.counts_per_pixel_x = 0.50f;
    config.counts_per_pixel_y = 0.50f;
    config.max_counts_per_frame = 12.0f;
    config.acquisition_range_percent = 100.0f;
    Aim aim(config);

    constexpr int kFrameCount = 240;
    constexpr int kCommandDelayFrames = 2;
    constexpr float kFrameSeconds = 0.005f;
    constexpr float kCameraResponse = 0.85f;
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);

    float world_target_x = 52.0f;
    float camera_x = 0.0f;    FixtureBackground fixture_background;
    float delayed_commands[kCommandDelayFrames]{};
    float previous_observed_error = 0.0f;
    int previous_settle_command_sign = 0;
    int initial_lead_frames = 0;
    int settled_lead_frames = 0;
    int late_settled_lead_frames = 0;
    int rearmed_lead_frames = 0;
    int settle_command_frames = 0;
    int settle_direction_reversals = 0;
    int first_reverse_command_frame = -1;
    int base_point_outside_frames = 0;
    int lead_limit_violation_frames = 0;
    int command_direction_violation_frames = 0;
    bool crossed_after_camera_feedback = false;
    float maximum_settle_error = 0.0f;

    // 世界目标和镜头使用同一角度等效像素坐标。历史鼠标命令经过固定
    // 两帧延迟改变镜头，下一帧观测位置按 world - camera 反向变化。
    for (int index = 0; index < kFrameCount; ++index) {
        const int delay_slot = index % kCommandDelayFrames;
        camera_x += delayed_commands[delay_slot] /
            config.counts_per_pixel_x * kCameraResponse;
        delayed_commands[delay_slot] = 0.0f;

        float world_velocity = 0.0f;
        if (index < 70) {
            world_velocity = 280.0f;
        } else if (index < 115) {
            world_velocity = -320.0f;
        } else if (index >= 175) {
            world_velocity = 260.0f;
        }
        world_target_x += world_velocity * kFrameSeconds;

        const float observed_x = 160.0f + world_target_x - camera_x;
        const float observed_error = observed_x - 160.0f;
        if (index > 0 && previous_observed_error > 0.0f &&
            observed_error < 0.0f) {
            crossed_after_camera_feedback = true;
        }
        previous_observed_error = observed_error;

        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::milliseconds(index * 5));
        frame.control_at = frame.captured_at + std::chrono::milliseconds(18);
        frame.lock_active = true;
        frame.detections = {body(observed_x, 160.0f)};
        fixture_background.observe(frame, camera_x);        const AimResult result = aim.process(frame);

        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "闭环视角反馈期间每帧都必须保留合法目标");
        if (!result.has_target) continue;

        const bool base_inside =
            result.target.base_aim_x >= result.target.x1 &&
            result.target.base_aim_x <= result.target.x2 &&
            result.target.base_aim_y >= result.target.y1 &&
            result.target.base_aim_y <= result.target.y2;
        if (!base_inside) ++base_point_outside_frames;
        const float maximum_lead = std::hypot(
            result.target.x2 - result.target.x1,
            result.target.y2 - result.target.y1) *
            config.max_prediction_lead_percent / 100.0f;
        if (std::hypot(result.target.lead_x, result.target.lead_y) >
            maximum_lead + 0.01f) {
            ++lead_limit_violation_frames;
        }

        if (index >= 1 && index < 70 && result.target.lead_active) {
            ++initial_lead_frames;
        }
        if (index >= 155 && index < 175 && result.target.lead_active) {
            ++settled_lead_frames;
        }
        if (index >= 165 && index < 175 && result.target.lead_active) {
            ++late_settled_lead_frames;
        }
        if (index >= 185 && result.target.lead_active) {
            ++rearmed_lead_frames;
        }

        const float final_error_x = result.target.aim_x -
            frame.control_center_x;
        const float final_error_y = result.target.aim_y -
            frame.control_center_y;
        if (result.has_command) {
            const float command_dot_error =
                result.command.dx_counts * final_error_x +
                result.command.dy_counts * final_error_y;
            if (command_dot_error <= 0.0f) {
                ++command_direction_violation_frames;
            }
            delayed_commands[delay_slot] =
                static_cast<float>(result.command.dx_counts);
            if (index >= 70 && first_reverse_command_frame < 0 &&
                result.command.dx_counts < 0) {
                first_reverse_command_frame = index;
            }
        }

        if (index >= 155 && index < 175) {
            maximum_settle_error = std::max(
                maximum_settle_error, std::fabs(final_error_x));
            if (result.has_command) {
                ++settle_command_frames;
                const int command_sign = result.command.dx_counts < 0 ? -1 : 1;
                if (previous_settle_command_sign != 0 &&
                    command_sign != previous_settle_command_sign) {
                    ++settle_direction_reversals;
                }
                previous_settle_command_sign = command_sign;
            }
        }
    }

    expect(crossed_after_camera_feedback,
           "闭环模型必须实际覆盖鼠标命令改变视角后目标越过准星的反馈");
    expect(base_point_outside_frames == 0,
           "闭环预测期间基础追踪点必须始终位于当前目标框内");
    expect(lead_limit_violation_frames == 0,
           "预测点允许位于框外，但提前向量不得超过用户最大距离门禁");
    expect(command_direction_violation_frames == 0,
           "闭环命令必须始终朝向本帧基础点或预测最终点");
    expect(initial_lead_frames > 0,
           "闭环持续运动且形成足够轴向误差时必须进入预测，首次=" +
               std::to_string(initial_lead_frames) +
               "，恢复阶段=" + std::to_string(rearmed_lead_frames));
    expect(first_reverse_command_frame >= 70 &&
               first_reverse_command_frame <= 85,
           "世界目标突然反向后，闭环控制必须在有界帧数内反向响应");
    expect(settled_lead_frames <= 6 && late_settled_lead_frames == 0,
           "静止归位阶段只允许短暂过渡，后半段必须退出预测，实际预测帧=" +
               std::to_string(settled_lead_frames) +
               "，后半段预测帧=" +
               std::to_string(late_settled_lead_frames));
    expect(maximum_settle_error <= 4.0f &&
               settle_direction_reversals <= 2,
           "静止归位阶段不得形成持续往返的闭环极限环，最大误差=" +
               std::to_string(maximum_settle_error) +
               "，命令帧=" + std::to_string(settle_command_frames) +
               "，方向反转=" + std::to_string(settle_direction_reversals));
}

void test_control_trajectory_never_moves_away_from_target() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.smoothing = 0.35f;
    config.counts_per_pixel_x = 1.0f;
    config.counts_per_pixel_y = 1.0f;
    config.max_counts_per_frame = 50.0f;
    config.max_center_distance = 0.50f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);

    AimFrame right = make_frame(1, base);
    right.detections = {body(250.0f, 160.0f)};
    const AimResult right_result = aim.process(right);
    AimFrame left = make_frame(2, base + std::chrono::milliseconds(10));
    left.detections = {body(70.0f, 160.0f)};
    const AimResult left_result = aim.process(left);
    AimFrame left_again = make_frame(
        3, base + std::chrono::milliseconds(20));
    left_again.detections = {body(70.0f, 160.0f)};
    const AimResult left_again_result = aim.process(left_again);

    expect(right_result.has_command &&
               right_result.command.dx_counts > 0 &&
               (!left_result.has_command ||
                left_result.command.dx_counts <= 0) &&
               left_again_result.has_command &&
               left_again_result.command.dx_counts < 0,
           "目标反向时不得沿历史动量继续远离当前框内瞄点");
}

void test_integral_tracks_constant_velocity_with_bounded_error() {
    struct ClosedLoopResult {
        float mean_error = 0.0f;
        int maximum_no_command = 0;
        int quantization_gap_frames = 0;
        int moving_command_frames = 0;
    };
    constexpr float kFrameSeconds = 1.0f / 240.0f;
    constexpr float kCameraResponse = 0.85f;
    const auto run_case = [&](float target_velocity,
                              float initial_error = 32.0f,
                              int no_command_measure_start = 80,
                              bool align_vertical_aim = false,
                              float camera_response = 0.85f) {
        AimConfig config;
        config.min_confirmed_hits = 1;
        config.deadzone_pixels = 0.75f;
        config.smoothing = 0.50f;
        config.counts_per_pixel_x = 0.40f;
        config.counts_per_pixel_y = 0.40f;
        config.max_counts_per_frame = 12.0f;
        config.acquisition_range_percent = 100.0f;
        Aim aim(config);
        const auto base = std::chrono::steady_clock::now() +
            std::chrono::seconds(1);
        float world_target_x = initial_error;
        float camera_x = 0.0f;
        float error_sum = 0.0f;
        int measured_frames = 0;
        int consecutive_no_command = 0;
        int maximum_no_command = 0;
        int moving_command_frames = 0;

        for (int index = 0; index < 420; ++index) {
            world_target_x += target_velocity * kFrameSeconds;
            const float observed_error = world_target_x - camera_x;
            AimFrame frame = make_frame(
                static_cast<std::uint64_t>(index + 1),
                base + std::chrono::microseconds(
                    static_cast<long long>(index * 1000000.0f / 240.0f)));
            frame.lock_active = true;
            frame.detections = {body(
                160.0f + observed_error,
                align_vertical_aim ? 172.0f : 160.0f)};
            const AimResult result = aim.process(frame);
            if (result.has_command && result.command.dx_counts != 0) {
                camera_x += result.command.dx_counts /
                    config.counts_per_pixel_x * camera_response;
                consecutive_no_command = 0;
                ++moving_command_frames;
            } else if (index >= no_command_measure_start) {
                ++consecutive_no_command;
                maximum_no_command = std::max(
                    maximum_no_command, consecutive_no_command);
            }

            if (index >= 240) {
                // 误差必须对应输入观测时刻；本帧命令作用之后、下一次世界
                // 位移之前的混合时相会把维持目标运动的必要一步计为反向误差。
                error_sum += std::fabs(observed_error);
                ++measured_frames;
            }
        }
        // 整数命令一个量子的相机位移除以每帧目标位移，给出维持所需
        // 最大间隔；不能要求比这个周期更密的同向整数，否则只能过冲。
        const float command_quantum = camera_response / config.counts_per_pixel_x;
        const int quantization_gap_frames = std::max(0,
            static_cast<int>(std::ceil(command_quantum /
                (std::fabs(target_velocity) * kFrameSeconds))) - 1);
        return ClosedLoopResult{error_sum / measured_frames, maximum_no_command,
                                quantization_gap_frames, moving_command_frames};
    };

    const ClosedLoopResult normal = run_case(180.0f);
    expect(normal.mean_error <= 0.75f,
           "0.40 增益下，真实积分必须把恒速目标的动态稳态误差限制在 0.75 px 内，实际=" +
               std::to_string(normal.mean_error));
    expect(normal.moving_command_frames > 0 &&
               normal.maximum_no_command <= std::max(1, normal.quantization_gap_frames),
           "恒速目标不得超出整数相机量子所需间隔停发，最长停发=" +
               std::to_string(normal.maximum_no_command));

    const ClosedLoopResult subcount = run_case(
        60.0f, 0.5f, 0, true, 0.20f);
    expect(subcount.maximum_no_command <= 4,
           "低速移动目标的亚整数命令必须跨帧分摊，最长停发=" +
               std::to_string(subcount.maximum_no_command));

    // 实机第六轮的命令中位数为 3 counts；高恒速用例要求内部保持量可覆盖
    // 这一档位，避免再次由积分硬上限制造稳定跟随误差。
    const ClosedLoopResult fast = run_case(720.0f);
    expect(fast.mean_error <= 2.0f,
           "高恒速目标不得破坏原有动态稳态误差门禁，实际=" +
               std::to_string(fast.mean_error));
    expect(fast.maximum_no_command <= 1,
           "高恒速目标不得周期停发，最长停发=" +
               std::to_string(fast.maximum_no_command));

    const ClosedLoopResult real_demand = run_case(
        480.0f, 32.0f, 80, false, 0.20f);
    expect(real_demand.mean_error <= 0.50f,
           "低响应闭环必须覆盖实机约 4-count 维持档，动态稳态误差=" +
               std::to_string(real_demand.mean_error));
}

void test_current_deadzone_crossing_preserves_x_maintenance_state() {
    using namespace aim_x_deadzone_state_replay_fixture;
    const auto replay = [](const auto& samples, bool perturb_one_sample, bool zero_backend = false, bool isolate_pair = false, int perturb_pixel = 2237) {
        AimConfig config;
        config.person_class_ids = {0, 2};
        config.head_class_ids = {1, 3};
        config.high_confidence = 0.25f;
        config.low_confidence = 0.10f;
        config.min_confirmed_hits = 2;
        config.max_lost_frames = 8;
        config.min_iou = 0.10f;
        config.max_center_distance = 0.25f;
        config.switch_margin = 0.20f;
        config.switch_confirm_frames = 3;
        config.switch_cooldown_frames = 5;
        config.acquisition_range_percent = 90.0f;
        config.body_aim_height_ratio = 0.35f;
        config.body_aim_range_percent = 50.0f;
        config.deadzone_pixels = 1.5f;
        config.smoothing = 0.475f;
        config.counts_per_pixel_x = 0.425f;
        config.counts_per_pixel_y = 0.400f;
        config.max_counts_per_frame = 14.0f;
        config.enable_delay_compensation = true;
        config.control_delay_ms = 15.0f;
        config.max_delay_compensation_ms = 44.0f;
        config.max_delay_compensation_percent = 15.0f;
        config.enable_prediction = false;
        config.max_prediction_lead_percent = 35.0f;
        config.predicted_gain = 0.5f;
        Aim aim(config);
        const auto base = std::chrono::steady_clock::time_point(
            std::chrono::seconds(100));
        const auto duration = [](std::int64_t nanoseconds) {
            return std::chrono::duration_cast<
                std::chrono::steady_clock::duration>(
                    std::chrono::nanoseconds(nanoseconds));
        };
        std::vector<AimResult> trace;
        for (const auto& sample : samples) {
            AimFrame frame = make_frame(
                sample.sequence, base + duration(sample.observation_ns));
            frame.control_at = base + duration(sample.control_ns);
            frame.lock_active = true;
            for (int index = 0; index < sample.detection_count; ++index) {
                auto detection = sample.detections[
                    static_cast<std::size_t>(index)];
                // 成对负控只改变一次源观测的 X，幅度取既有 deadzone。
                // 后续时间、原观测、Y、模型参数完全相同；它是噪声敏感性
                // 合同，不是宣称该合成观测真实发生过或预测实际相机轨迹。
                if (perturb_one_sample && sample.pixel == perturb_pixel) {
                    detection.x1 -= config.deadzone_pixels;
                    detection.x2 -= config.deadzone_pixels;
                }
                frame.detections.push_back(detection);
            }
            const auto result = aim.process(frame);
            expect(result.status == AimStatus::SUCCESS &&
                       (result.has_target ||
                        sample.sequence == samples.front().sequence),
                   "当前真实前缀首帧完成冷启动后必须逐帧保持目标");
            if (result.has_command) {
                // 成对前缀正常完成；仅从扰动帧起合法拒绝应用本分支命令，
                // 隔离自身库存变化。其它负控仍保持原完成政策。
                // 原没有回执的帧 offset 为零，只确认本次软件请求；
                // 不将改变后的 counts 冒充原 Run 的真实后端完成量。
                expect(aim.record_backend_completed_command(
                           frame.sequence,
                           frame.control_at + duration(sample.backend_offset_ns),
                           (zero_backend || (isolate_pair && sample.pixel >= perturb_pixel)) ? 0 : result.command.dx_counts,
                           (zero_backend || (isolate_pair && sample.pixel >= perturb_pixel)) ? 0 : result.command.dy_counts),
                       "当前 X 状态回归必须只确认本次生成的整数请求");
            }
            trace.push_back(result);
        }
        return trace;
    };
    const auto primary = replay(kPrimary, false, false, true);
    const auto reference = replay(kPrimary, true, false, true);
    int command_deficit = 0;
    int last_request_before_crossing = 0;
    for (std::size_t index = 0; index < kPrimary.size(); ++index) {
        const auto& sample = kPrimary[index];
        const auto& actual = primary[index];
        const auto& comparison = reference[index];
        if (sample.pixel == 2236) {
            last_request_before_crossing = std::abs(actual.command.dx_counts);
            expect(actual.has_command && actual.command.dx_counts != 0 &&
                       actual.command.dx_counts == comparison.command.dx_counts &&
                       actual.control.execution_unseen_command_x_counts != 0.0 &&
                       actual.control.feedforward_x_counts != 0.0f &&
                       actual.control.feedforward_x_counts == comparison.control.feedforward_x_counts,
                   "成对隔离必须具有真实正常完成的非空共同前缀和非零 R，不能全程清空输出");
        }
        if (sample.pixel >= 2237) {
            expect(actual.control.execution_unseen_command_x_counts == comparison.control.execution_unseen_command_x_counts &&
                       actual.control.pending_net_x_counts == comparison.control.pending_net_x_counts &&
                       actual.control.pending_absolute_x_counts == comparison.control.pending_absolute_x_counts,
                   "分叉后合法零应用必须保持两支真实库存相同，不能让本支 q 改变对照前提");
            expect(std::isfinite(actual.control.feedforward_x_counts) &&
                       std::isfinite(comparison.control.feedforward_x_counts) &&
                       actual.control.feedforward_x_counts != 0.0f &&
                       comparison.control.feedforward_x_counts != 0.0f,
                   "成对扰动窗口必须保留非空有限 R 状态");
        }
        if (sample.pixel == 2237) {
            expect(std::fabs(actual.target.base_aim_x - 160.0f) < 1.5f &&
                       std::fabs(comparison.target.base_aim_x - 160.0f) < 1.5f &&
                       (actual.target.base_aim_x - 160.0f) *
                           (comparison.target.base_aim_x - 160.0f) < 0.0f,
                   "成对单帧扰动必须只在既有 X deadzone 内改变位置符号");
            // filtered公开字段现在表示实际接受的PI份额，不再是旧方向门后的零值。
            // 当前同向位置校正可以非零，但不能把它报告为M或量化空洞。
            expect(!actual.control.quantization_zero_x &&
                       actual.command.dx_counts *
                           (actual.target.base_aim_x - 160.0f) >= 0.0f &&
                       std::isfinite(actual.control.filtered_x_counts) &&
                       actual.control.modelled_response_x_counts == 0.0f,
                   "当前位置PI不得冒充量化空洞或运动追加，filtered/M/q/量化零=" +
                       std::to_string(actual.control.filtered_x_counts) + "/" +
                       std::to_string(actual.control.modelled_response_x_counts) + "/" +
                       std::to_string(actual.command.dx_counts) + "/" +
                       std::to_string(actual.control.quantization_zero_x));
        }
        if (sample.pixel < 2238) continue;
        expect(actual.command.dx_counts != 0 && comparison.command.dx_counts != 0,
               "后继三帧必须具有非空维持请求，不能以零输出满足敏感度上限");
        command_deficit += actual.command.dx_counts -
            comparison.command.dx_counts;
        expect(actual.command.dx_counts *
                       (actual.target.base_aim_x - 160.0f) >= 0.0f &&
                   actual.command.dy_counts == sample.expected_dy &&
                   actual.command.dy_counts == comparison.command.dy_counts &&
                   std::hypot(static_cast<float>(actual.command.dx_counts),
                              static_cast<float>(actual.command.dy_counts)) <= 14.0f,
               "死区状态保留不得改变当前方向、Y 或二维 14-count 合同");
        // 分叉从2237起合法回执零应用，未执行位置差允许继续累积纠偏。
        // 独立配对分支只改2237一次源观测且库存相同：逐帧与累计都只能
        // 相差一计数，不能用自身新请求证明自身预算合理。
        expect(std::abs(actual.command.dx_counts) <=
                   std::abs(comparison.command.dx_counts) + 1,
               "单帧死区换侧不得相对同库存独立配对增加超过一计数，pixel=" +
                   std::to_string(sample.pixel) + "，当前/前缀=" +
                   std::to_string(actual.command.dx_counts) + "/" +
                   std::to_string(last_request_before_crossing));
    }
    expect(std::abs(command_deficit) <= 1,
           "单帧 deadzone 内换侧不得清掉同一真实前缀随后三帧的 X 维持能力；"
           "与成对观测的累计整数差=" + std::to_string(command_deficit));

    // 历史 X-only 的逐帧Y整数保留为诊断；新合同独立验证同源基础几何。
    const auto check_y_contract = [](const auto& sample, const AimResult& actual,
                                      const AimResult& geometry, const char* context) {
        std::cout << "HISTORICAL_Y," << context << ',' << sample.pixel << ','
                  << sample.sequence << ',' << actual.command.dy_counts << ','
                  << sample.expected_dy << ',' << actual.target.base_aim_y << '\n';
        expect(actual.status == AimStatus::SUCCESS && geometry.status == AimStatus::SUCCESS &&
                   actual.has_target && geometry.has_target &&
                   actual.target.track_id == geometry.target.track_id &&
                   std::isfinite(actual.target.base_aim_y) && std::isfinite(actual.target.aim_y) &&
                   std::fabs(actual.target.base_aim_y - geometry.target.base_aim_y) <= 0.001f &&
                   actual.target.base_aim_y >= actual.target.y1 && actual.target.base_aim_y <= actual.target.y2,
               "451/2257同源合法backend对照必须保持当前基础Y几何和身份");
        const float error_y = actual.target.base_aim_y - 160.0f;
        expect((std::fabs(error_y) <= 1.5f || actual.command.dy_counts * error_y >= 0.0f) &&
                   std::hypot(static_cast<float>(actual.command.dx_counts),
                              static_cast<float>(actual.command.dy_counts)) <= 14.0f,
               "451/2257 Y死区外不得反向且必须保持二维14-count上限");
    };
    const auto slowing = replay(kSlowing, false);
    const auto slowing_geometry = replay(kSlowing, false, true);
    int reverse_request_sum = 0;
    for (std::size_t index = 0; index < kSlowing.size(); ++index) {
        if (kSlowing[index].pixel < 451) continue;
        const auto& result = slowing[index];
        check_y_contract(kSlowing[index], result, slowing_geometry[index], "slowing");
        expect(result.command.dx_counts * (result.target.base_aim_x - 160.0f) >= 0.0f,
               "451 减速与后继反侧必须保留当前X方向");
        if (kSlowing[index].pixel >= 453) {
            reverse_request_sum += std::max(0, result.command.dx_counts);
        }
    }
    // 原30-count界来自旧控制器的固定画面回放，不是当前反馈质量上界。
    // 状态敏感性由下方同库存配对检查；过付质量由独立world/plant闭环检查。
    // 在452单帧死区扰动前共享全部状态；之后两支都零应用，隔离自身库存。
    // 这直接检查状态寿命引起的额外反侧请求，不把旧画面当新命令的物理反馈。
    const auto slowing_pair_a = replay(kSlowing, false, false, true, 452);
    const auto slowing_pair_b = replay(kSlowing, true, false, true, 452);
    int slowing_pair_difference = 0;
    int slowing_pair_requests = 0;
    for (std::size_t index = 0; index < kSlowing.size(); ++index) {
        const auto pixel = kSlowing[index].pixel;
        const auto& a = slowing_pair_a[index];
        const auto& b = slowing_pair_b[index];
        if (pixel == 451) {
            expect(a.command.dx_counts != 0 &&
                       a.command.dx_counts == b.command.dx_counts &&
                       a.control.feedforward_x_counts != 0.0f &&
                       a.control.feedforward_x_counts == b.control.feedforward_x_counts &&
                       a.control.execution_unseen_command_x_counts != 0.0 &&
                       a.control.execution_unseen_command_x_counts == b.control.execution_unseen_command_x_counts,
                   "452减速配对必须从非空命令、R和库存的共同前缀分叉");
        }
        if (pixel < 452) continue;
        expect(a.control.execution_unseen_command_x_counts == b.control.execution_unseen_command_x_counts &&
                   a.control.pending_net_x_counts == b.control.pending_net_x_counts &&
                   a.control.pending_absolute_x_counts == b.control.pending_absolute_x_counts,
               "452分叉后两支零应用须保持相同执行库存和完成库存");
        if (pixel == 452) {
            const float error_a = a.target.base_aim_x - 160.0f;
            const float error_b = b.target.base_aim_x - 160.0f;
            expect(std::fabs(error_a) < 1.5f && std::fabs(error_b) < 1.5f &&
                       error_a * error_b < 0.0f &&
                       a.control.feedforward_x_counts != 0.0f &&
                       b.control.feedforward_x_counts != 0.0f,
                   "452只在死区内改变误差符号，不能清空两支原有R");
            continue;
        }
        const int difference = std::abs(a.command.dx_counts - b.command.dx_counts);
        slowing_pair_difference += difference;
        slowing_pair_requests += std::abs(a.command.dx_counts) + std::abs(b.command.dx_counts);
        expect(difference <= 1 &&
                   a.command.dx_counts * (a.target.base_aim_x - 160.0f) >= 0.0f &&
                   b.command.dx_counts * (b.target.base_aim_x - 160.0f) >= 0.0f &&
                   a.command.dy_counts == b.command.dy_counts &&
                   std::hypot(static_cast<float>(a.command.dx_counts), static_cast<float>(a.command.dy_counts)) <= 14.0f &&
                   std::hypot(static_cast<float>(b.command.dx_counts), static_cast<float>(b.command.dy_counts)) <= 14.0f,
               "452死区扰动不得增加后继反侧请求且须保持方向、Y和二维上限");
    }
    expect(slowing_pair_requests > 0 && slowing_pair_difference <= 1,
           "452非空后继累计绝对请求差不得超过一计数，实际=" +
               std::to_string(slowing_pair_difference));
    const auto rebound = replay(kRebound, false);
    const auto rebound_geometry = replay(kRebound, false, true);
    int request_before_rebound = 0;
    for (std::size_t index = 0; index < kRebound.size(); ++index) {
        const auto& sample = kRebound[index];
        const auto& result = rebound[index];
        if (sample.pixel == 2255) {
            request_before_rebound = std::abs(result.command.dx_counts);
        }
        if (sample.pixel < 2257) continue;
        check_y_contract(sample, result, rebound_geometry[index], "rebound");
        expect(result.command.dx_counts * (result.target.base_aim_x - 160.0f) >= 0.0f,
               "2257 短暂回到原侧及随后的真实换侧不得放出旧X方向命令");
        if (sample.pixel == 2257) {
            // 两帧的观测间隔、位置和库存均不同，前帧整数不是同状态预算。
            // 保留历史差异供追溯，不用它替代下方配对及独立闭环质量门。
            std::cout << "[历史预算] 2257请求/2255幅度="
                      << result.command.dx_counts << '/' << request_before_rebound << '\n';
        }
    }
    // 同一2256前缀，只在死区内改一次X，分叉后均零应用，独立观察
    // 2257请求是否来自换侧清理；闭环质量由独立world/plant门并列检查。
    const auto rebound_pair_a = replay(kRebound, false, false, true, 2256);
    const auto rebound_pair_b = replay(kRebound, true, false, true, 2256);
    int rebound_pair_difference = 0;
    int rebound_pair_requests = 0;
    for (std::size_t index = 0; index < kRebound.size(); ++index) {
        const auto& a = rebound_pair_a[index];
        const auto& b = rebound_pair_b[index];
        if (kRebound[index].pixel == 2255) {
            expect(a.command.dx_counts != 0 &&
                       a.command.dx_counts == b.command.dx_counts &&
                       a.control.feedforward_x_counts != 0.0f &&
                       a.control.feedforward_x_counts == b.control.feedforward_x_counts &&
                       a.control.execution_unseen_command_x_counts != 0.0 &&
                       a.control.execution_unseen_command_x_counts == b.control.execution_unseen_command_x_counts,
                   "2256配对必须从非空命令、R和库存的共同前缀分叉");
        }
        if (kRebound[index].pixel < 2256) continue;
        expect(a.control.execution_unseen_command_x_counts == b.control.execution_unseen_command_x_counts &&
                   a.control.pending_net_x_counts == b.control.pending_net_x_counts &&
                   a.control.pending_absolute_x_counts == b.control.pending_absolute_x_counts,
               "2256配对必须保持同历史、分叉后同零应用库存");
        if (kRebound[index].pixel == 2256) {
            const float error_a = a.target.base_aim_x - 160.0f;
            const float error_b = b.target.base_aim_x - 160.0f;
            expect(std::fabs(error_a) < 1.5f && std::fabs(error_b) < 1.5f &&
                       error_a * error_b < 0.0f &&
                       a.control.feedforward_x_counts != 0.0f &&
                       b.control.feedforward_x_counts != 0.0f,
                   "2256只在死区内改变误差符号，不能清空两支原有R");
        }
        if (kRebound[index].pixel >= 2257) {
            rebound_pair_difference += std::abs(a.command.dx_counts - b.command.dx_counts);
            rebound_pair_requests += std::abs(a.command.dx_counts) + std::abs(b.command.dx_counts);
            expect(std::abs(a.command.dx_counts - b.command.dx_counts) <= 1 &&
                       a.command.dx_counts * (a.target.base_aim_x - 160.0f) >= 0.0f &&
                       b.command.dx_counts * (b.target.base_aim_x - 160.0f) >= 0.0f &&
                       a.command.dy_counts == b.command.dy_counts &&
                       std::hypot(static_cast<float>(a.command.dx_counts), static_cast<float>(a.command.dy_counts)) <= 14.0f &&
                       std::hypot(static_cast<float>(b.command.dx_counts), static_cast<float>(b.command.dy_counts)) <= 14.0f,
                   "2256单帧死区换侧不得增加后继纠偏且两支须保持方向、Y和二维上限");
        }
    }
    expect(rebound_pair_requests > 0 && rebound_pair_difference <= 1,
           "2256死区扰动后累计绝对请求差不得超过一计数，实际=" +
               std::to_string(rebound_pair_difference));
    std::cout << "6970875 deadzone 状态成对回归: 后继三帧整数差="
              << command_deficit << "，减速反侧请求总量="
              << reverse_request_sum << '\n';
}

void test_deadzone_state_settles_with_noise_and_release() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.acquisition_range_percent = 100.0f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.4f;
    config.max_counts_per_frame = 14.0f;
    config.deadzone_pixels = 1.5f;
    config.enable_prediction = false;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.body_aim_height_ratio = 0.5f;
    for (int direction : {-1, 1}) {
        Aim aim(config);
        std::array<int, 4> delayed_commands{};
        float world_x = 24.0f * direction;
        float camera_x = 0.0f;
        int tail_commands = 0;
        float tail_max_error = 0.0f;
        const auto base = std::chrono::steady_clock::time_point(
            std::chrono::seconds(100));
        for (int index = 0; index < 900; ++index) {
            const auto slot = static_cast<std::size_t>(index % 4);
            // 固定的既有测试模型，实际像素由候选自己的请求驱动。
            // 它仅约束停止/噪声稳定性，不代表真实 KMBOX 的响应模型。
            camera_x += delayed_commands[slot] /
                config.counts_per_pixel_x * 0.20f;
            delayed_commands[slot] = 0;
            if (index < 120) {
                world_x += direction * (320.0f * 0.75f) / 240.0f;
            }
            const float noise = index >= 120
                ? (index % 2 == 0 ? 1.0f : -1.0f) *
                      config.deadzone_pixels * 0.25f
                : 0.0f;
            auto frame = make_frame(
                static_cast<std::uint64_t>(index + 1),
                base + std::chrono::microseconds(index * 4167LL));
            frame.control_at = frame.captured_at + std::chrono::milliseconds(1);
            frame.lock_active = !(index >= 720 && index < 780);
            frame.detections = {body_box(
                160.0f + world_x - camera_x + noise, 160.0f, 44.8f, 89.6f)};
            const auto result = aim.process(frame);
            expect(result.has_target, "死区噪声及松键重锁必须保留目标");
            const int dx = result.has_command ? result.command.dx_counts : 0;
            if (result.has_command) {
                expect(aim.record_backend_completed_command(
                           frame.sequence,
                           frame.control_at + std::chrono::microseconds(100),
                           frame.lock_active ? dx : 0,
                           frame.lock_active ? result.command.dy_counts : 0),
                       "松键时只能确认未应用零量，锁键时只确认本次请求");
            }
            expect(dx * (result.target.base_aim_x - 160.0f) >= 0.0f &&
                       result.command.dy_counts == 0 &&
                       std::abs(dx) <= 14,
                   "死区噪声状态不得生成反向、跨轴或超上限请求");
            // 与 Runtime 的锁键执行边界相同：预计算结果不等于已应用量。
            if (frame.lock_active) delayed_commands[slot] = dx;
            if (index >= 540) {
                tail_commands += std::abs(delayed_commands[slot]);
                tail_max_error = std::max(
                    tail_max_error, std::fabs(world_x - camera_x));
            }
        }
        expect(tail_commands == 0 && tail_max_error <= config.deadzone_pixels,
               "保留的 X 状态必须在停止、持续死区噪声、松键与重锁后安静收敛；"
               "尾部请求/误差=" + std::to_string(tail_commands) + "/" +
                   std::to_string(tail_max_error));
    }
}

void test_delayed_closed_loop_holds_moving_base_point(bool record_completion = false) {
    constexpr float kFrameSeconds = 1.0f / 240.0f;
    constexpr int kActuationDelayFrames = 4;
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.50f;
    config.counts_per_pixel_x = 0.40f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 12.0f;
    config.acquisition_range_percent = 100.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 16.0f;
    config.max_delay_compensation_percent = 15.0f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    std::array<int, kActuationDelayFrames> delayed_commands{};
    float world_target_x = 24.0f;
    float camera_x = 0.0f;
    float error_sum = 0.0f;
    float maximum_error = 0.0f;
    std::vector<float> measured_errors;
    measured_errors.reserve(480);
    int measured_frames = 0;
    int consecutive_no_command = 0;
    int maximum_no_command = 0;
    int previous_horizontal_command = 0;

    for (int index = 0; index < 960; ++index) {
        // 低响应与周期变速会先建立较大保持积分，再突然降低维持需求，覆盖实机报告中的过零停发。
        camera_x += delayed_commands[index % kActuationDelayFrames] /
            config.counts_per_pixel_x * 0.20f;
        delayed_commands[index % kActuationDelayFrames] = 0;
        const float target_velocity = (index / 120) % 2 == 0
            ? 480.0f : 180.0f;
        world_target_x += target_velocity * kFrameSeconds;
        const float observed_error = world_target_x - camera_x;
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(
                static_cast<long long>(index * 1000000.0f / 240.0f)));
        frame.control_at = frame.captured_at + std::chrono::milliseconds(1);
        frame.lock_active = true;
        frame.detections = {body(160.0f + observed_error, 160.0f)};
        const AimResult result = aim.process(frame);
        if (record_completion && result.has_command) {
            expect(aim.record_backend_completed_command(
                       frame.sequence,
                       frame.control_at + std::chrono::microseconds(100),
                       result.command.dx_counts, result.command.dy_counts),
                   "带完成库存的周期变速镜像必须只确认本次请求");
        }
        const int horizontal_command = result.has_command
            ? result.command.dx_counts : 0;
        const float base_error = result.target.base_aim_x - frame.control_center_x;
        const float execution_p = result.control.execution_proportional_x_counts;
        expect(result.has_target && std::isfinite(base_error) &&
                   std::isfinite(execution_p) &&
                   std::isfinite(result.control.desired_x_counts) &&
                   std::hypot(static_cast<float>(horizontal_command),
                       static_cast<float>(result.has_command ? result.command.dy_counts : 0)) <=
                       config.max_counts_per_frame,
               "周期变速闭环必须保持有限目标、请求与原二维整数上限");
        if (previous_horizontal_command * horizontal_command < 0) {
            // 同一帧可以越过离散零：必须有当前实际误差及执行点纠偏共同支持。
            expect(horizontal_command * observed_error > 0.0f &&
                       horizontal_command * base_error > 0.0f &&
                       horizontal_command * execution_p > 0.0f &&
                       horizontal_command * result.control.desired_x_counts > 0.0f,
                   "无中间零帧的反向必须由真实误差、基础点、执行P及浮点请求支持");
        }
        previous_horizontal_command = horizontal_command;
        if (result.has_command) {
            delayed_commands[index % kActuationDelayFrames] =
                result.command.dx_counts;
            consecutive_no_command = 0;
        } else if (index >= 480) {
            ++consecutive_no_command;
            maximum_no_command = std::max(
                maximum_no_command, consecutive_no_command);
        }
        if (index >= 480) {
            const float error = std::fabs(world_target_x - camera_x);
            error_sum += error;
            maximum_error = std::max(maximum_error, error);
            measured_errors.push_back(error);
            ++measured_frames;
        }
    }

    std::sort(measured_errors.begin(), measured_errors.end());
    const float mean_error = error_sum / measured_frames;
    const float p95_error = measured_errors[
        static_cast<std::size_t>(measured_errors.size() * 0.95f)];
    expect(mean_error <= 10.0f && p95_error <= 16.1f,
           "15 ms/0.20 响应的周期变速闭环必须连续输出且误差有界；"
           "该用例不靠停发门压低反转次数，平均误差=" +
               std::to_string(mean_error) + "，最大误差=" +
               std::to_string(maximum_error) + ", P95=" +
               std::to_string(p95_error));
    expect(maximum_no_command <= 1,
           "15 ms 输出延迟闭环不得周期停发，最长停发=" +
               std::to_string(maximum_no_command));
}


void test_delayed_pose_closed_loop_keeps_tracking_pi_continuous() {
    constexpr float kFrameSeconds = 1.0f / 240.0f;
    constexpr int kActuationDelayFrames = 4;
    struct ReversalEvent {
        int frame;
        int command;
        float source_error;
        float physical_error;
        float world_velocity;
    };
    struct Trace {
        std::array<std::vector<ReversalEvent>, 6> reversals_by_segment;
        int execution_p_frames = 0;
        int unseen_inventory_frames = 0;
        int residual_role_frames = 0;
        float error_p95 = 0.0f;
        float input_second_p95 = 0.0f;
        float base_second_p95 = 0.0f;
        float final_second_p95 = 0.0f;
        float delay_second_p95 = 0.0f;
        float boundary_base_second_p95 = 0.0f;
        float boundary_final_second_p95 = 0.0f;
        int command_reversals = 0;
        int missed_true_reversals = 0;
        int wrong_direction_commands_after_base_crossing = 0;
        int maximum_high_speed_reverse_latency_frames = 0;
        int maximum_low_speed_reverse_latency_frames = 0;
        int maximum_reverse_zero_frames = 0;
        int legacy_reverse_state_frames = 0;
        int modelled_response_frames = 0;
        int source_phase_request_frames = 0;
        int weighted_observer_frames = 0;
        std::string first_command_reversal_context;
    };
    const auto base =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    const auto percentile = [](const std::vector<float>& values,
                               float fraction) {
        return values[std::min(
            values.size() - 1,
            static_cast<std::size_t>(values.size() * fraction))];
    };
    const auto run_case = [&](bool pose_enabled) {
        AimConfig config;
        config.min_confirmed_hits = 1;
        config.deadzone_pixels = 1.5f;
        config.smoothing = 0.475f;
        config.counts_per_pixel_x = 0.425f;
        config.counts_per_pixel_y = 0.40f;
        config.max_counts_per_frame = 14.0f;
        config.acquisition_range_percent = 100.0f;
        // 该回归只测 X；Y 瞄点固定在框中心，避免未建模的 Y 植物响应
        // 污染二维 deadzone 与向量整形。
        config.body_aim_height_ratio = 0.50f;
        config.enable_prediction = false;
        config.enable_delay_compensation = true;
        config.control_delay_ms = 15.0f;
        config.max_delay_compensation_ms = 44.0f;
        config.max_delay_compensation_percent = 15.0f;
        Aim aim(config);
        std::array<int, kActuationDelayFrames> delayed_commands{};
        float world_target_x = 24.0f;
        float camera_x = 0.0f;
        int previous_command_sign = 0;
        int previous_event_command_sign = 0;
        Trace trace;
        std::vector<float> true_errors;
        std::vector<float> observed_centers;
        std::vector<float> base_points;
        std::vector<float> final_points;
        std::vector<float> delay_offsets;
        std::vector<int> sample_frame_indices;
        constexpr std::array<float, 6> kTargetVelocities{
            480.0f, 180.0f, -480.0f, -180.0f, 180.0f, -180.0f};
        int active_reverse_direction = 0;
        float active_reverse_speed = 0.0f;
        int active_reverse_base_crossing_frame = -1;
        int active_reverse_zero_frames = 0;
        int expected_true_reversals = 0;
        int completed_true_reversals = 0;

        for (int index = 0; index < 720; ++index) {
            camera_x += delayed_commands[index % kActuationDelayFrames] /
                config.counts_per_pixel_x * 0.20f;
            delayed_commands[index % kActuationDelayFrames] = 0;
            const int motion_segment = std::min(
                static_cast<int>(kTargetVelocities.size()) - 1,
                index / 120);
            const float target_velocity =
                kTargetVelocities[static_cast<std::size_t>(motion_segment)];
            if (index > 0 && index % 120 == 0) {
                const float previous_target_velocity =
                    kTargetVelocities[static_cast<std::size_t>(
                        motion_segment - 1)];
                if (target_velocity * previous_target_velocity < 0.0f) {
                    active_reverse_direction = target_velocity < 0.0f ? -1 : 1;
                    active_reverse_speed = std::fabs(target_velocity);
                    active_reverse_base_crossing_frame = -1;
                    active_reverse_zero_frames = 0;
                    ++expected_true_reversals;
                }
            }
            world_target_x += target_velocity * kFrameSeconds;
            const int pose_phase_index = index % 34;
            const float pose_phase = pose_phase_index <= 17
                ? -1.0f + static_cast<float>(pose_phase_index) *
                    (2.0f / 17.0f)
                : 1.0f - static_cast<float>(pose_phase_index - 17) *
                    (2.0f / 17.0f);
            const float applied_pose = pose_enabled ? pose_phase : 0.0f;
            const float observed_x = 160.0f + world_target_x - camera_x;
            AimFrame frame = make_frame(
                static_cast<std::uint64_t>(index + 1),
                base + std::chrono::microseconds(
                    static_cast<long long>(index) * 4167));
            frame.control_at =
                frame.captured_at + std::chrono::milliseconds(1);
            frame.lock_active = true;
            frame.detections = {body_box(
                observed_x + applied_pose * 3.0f,
                160.0f,
                42.0f + applied_pose * 1.6f,
                90.0f + applied_pose * 1.8f)};
            const AimResult result = aim.process(frame);
            expect(result.status == AimStatus::SUCCESS && result.has_target,
                   "tracking 四帧反馈对照必须逐帧保留确认目标");
            if (!result.has_target) continue;
            if (result.control.evaluated) {
                if (result.control.residual_role_x) ++trace.residual_role_frames;
                if (std::fabs(result.control.execution_proportional_x_counts) > 0.001f) {
                    ++trace.execution_p_frames;
                }
                if (std::fabs(result.control.execution_unseen_command_x_counts) > 0.001) {
                    ++trace.unseen_inventory_frames;
                }
                expect(std::isfinite(result.control.execution_proportional_x_counts) &&
                           std::isfinite(result.control.shaped_x_counts) &&
                           std::isfinite(result.control.modelled_response_x_counts) &&
                           std::hypot(static_cast<float>(result.command.dx_counts),
                                      static_cast<float>(result.command.dy_counts)) <=
                               config.max_counts_per_frame + 0.001f &&
                           result.command.dy_counts == 0,
                       "固定与姿态X闭环须保持有限请求、冻结Y与最终二维cap");
                if (result.control.reverse_candidate_x ||
                    result.control.reverse_gate_blocked_x ||
                    result.control.reverse_probe_active_x ||
                    result.control.pending_inventory_hold_blocked_x) {
                    ++trace.legacy_reverse_state_frames;
                }
                if (std::fabs(
                        result.control.modelled_response_x_counts) > 0.001f) {
                    ++trace.modelled_response_frames;
                }
                if (std::fabs(
                        result.control.observer_phase_command_x_counts) >
                        0.001f) {
                    ++trace.source_phase_request_frames;
                }
                if (result.control.observer_consistency_weight_x > 0.01f) {
                    ++trace.weighted_observer_frames;
                }
                expect(
                    result.control.observer_consistency_weight_x >= 0.0f &&
                        result.control.observer_consistency_weight_x <= 1.0f,
                    "连续观察器一致性权重必须位于 [0,1]");
            }
            const int command_x = result.has_command
                ? result.command.dx_counts : 0;
            if (result.has_command) {
                delayed_commands[index % kActuationDelayFrames] = command_x;
            }
            if (active_reverse_direction != 0) {
                const float base_error_x =
                    result.target.base_aim_x - frame.control_center_x;
                if (active_reverse_base_crossing_frame < 0 &&
                    base_error_x * active_reverse_direction > 2.25f) {
                    active_reverse_base_crossing_frame = index;
                }
                if (active_reverse_base_crossing_frame >= 0) {
                    if (command_x * active_reverse_direction > 0) {
                        const int latency_frames =
                            index - active_reverse_base_crossing_frame;
                        if (active_reverse_speed >= 400.0f) {
                            trace.maximum_high_speed_reverse_latency_frames =
                                std::max(
                                    trace.maximum_high_speed_reverse_latency_frames,
                                    latency_frames);
                        } else {
                            trace.maximum_low_speed_reverse_latency_frames =
                                std::max(
                                    trace.maximum_low_speed_reverse_latency_frames,
                                    latency_frames);
                        }
                        trace.maximum_reverse_zero_frames = std::max(
                            trace.maximum_reverse_zero_frames,
                            active_reverse_zero_frames);
                        active_reverse_direction = 0;
                        ++completed_true_reversals;
                    } else if (command_x == 0) {
                        ++active_reverse_zero_frames;
                    } else {
                        ++trace.wrong_direction_commands_after_base_crossing;
                    }
                }
            }
            // 事件检查覆盖首个平台；原误差/二阶统计仍从120帧开始。
            if (command_x != 0) {
                const int event_sign = command_x < 0 ? -1 : 1;
                if (previous_event_command_sign != 0 &&
                    event_sign != previous_event_command_sign) {
                    trace.reversals_by_segment[static_cast<std::size_t>(motion_segment)].push_back({
                        index, command_x,
                        result.target.base_aim_x - frame.control_center_x,
                        world_target_x - camera_x, target_velocity});
                }
                previous_event_command_sign = event_sign;
            }
            if (index < 120) continue;

            true_errors.push_back(std::fabs(world_target_x - camera_x));
            observed_centers.push_back(
                observed_x + applied_pose * 3.0f);
            base_points.push_back(result.target.base_aim_x);
            final_points.push_back(result.target.aim_x);
            delay_offsets.push_back(result.target.delay_compensation_x);
            sample_frame_indices.push_back(index);
            // 不跳过原24帧边界窗口：记录每次真实变号，区分有证据的
            // 减速纠偏/恢复对与持续往返，而非把所有变号合为运动反向。
            if (command_x != 0) {
                const int command_sign = command_x < 0 ? -1 : 1;
                if (previous_command_sign != 0 &&
                    command_sign != previous_command_sign) {
                    ++trace.command_reversals;

                    if (trace.first_command_reversal_context.empty()) {
                        trace.first_command_reversal_context =
                            "frame=" + std::to_string(index) +
                            ",cmd=" + std::to_string(command_x) +
                            ",error=" + std::to_string(
                                world_target_x - camera_x) +
                            ",vx=" + std::to_string(
                                result.target.velocity_x) +
                            ",base=" + std::to_string(
                                result.target.base_aim_x) +
                            ",final=" + std::to_string(
                                result.target.aim_x) +
                            ",delay=" + std::to_string(
                                result.target.delay_compensation_x);
                    }
                }
                previous_command_sign = command_sign;
            }
        }

        std::vector<float> input_second_differences;
        std::vector<float> base_second_differences;
        std::vector<float> final_second_differences;
        std::vector<float> delay_second_differences;
        std::vector<float> boundary_base_second_differences;
        std::vector<float> boundary_final_second_differences;
        for (std::size_t index = 2; index < final_points.size(); ++index) {
            input_second_differences.push_back(std::fabs(
                observed_centers[index] -
                2.0f * observed_centers[index - 1] +
                observed_centers[index - 2]));
            const float base_second = std::fabs(
                base_points[index] - 2.0f * base_points[index - 1] +
                base_points[index - 2]);
            const float final_second = std::fabs(
                final_points[index] - 2.0f * final_points[index - 1] +
                final_points[index - 2]);
            base_second_differences.push_back(base_second);
            final_second_differences.push_back(final_second);
            delay_second_differences.push_back(std::fabs(
                delay_offsets[index] - 2.0f * delay_offsets[index - 1] +
                delay_offsets[index - 2]));
            if (sample_frame_indices[index] % 120 < 24) {
                boundary_base_second_differences.push_back(base_second);
                boundary_final_second_differences.push_back(final_second);
            }
        }
        std::sort(true_errors.begin(), true_errors.end());
        std::sort(input_second_differences.begin(),
                  input_second_differences.end());
        std::sort(base_second_differences.begin(),
                  base_second_differences.end());
        std::sort(final_second_differences.begin(),
                  final_second_differences.end());
        std::sort(delay_second_differences.begin(),
                  delay_second_differences.end());
        std::sort(boundary_base_second_differences.begin(),
                  boundary_base_second_differences.end());
        std::sort(boundary_final_second_differences.begin(),
                  boundary_final_second_differences.end());
        trace.error_p95 = percentile(true_errors, 0.95f);
        trace.input_second_p95 =
            percentile(input_second_differences, 0.95f);
        trace.base_second_p95 =
            percentile(base_second_differences, 0.95f);
        trace.final_second_p95 =
            percentile(final_second_differences, 0.95f);
        trace.delay_second_p95 =
            percentile(delay_second_differences, 0.95f);
        trace.boundary_base_second_p95 =
            percentile(boundary_base_second_differences, 0.95f);
        trace.boundary_final_second_p95 =
            percentile(boundary_final_second_differences, 0.95f);
        trace.missed_true_reversals =
            expected_true_reversals - completed_true_reversals;
        return trace;
    };

    const Trace fixed_box = run_case(false);
    const Trace pose_box = run_case(true);
    // 初次追赶与两次同向突减速至多一次完整回位；原24帧边界之外不再往返。
    bool fixed_transient_contract = true;
    for (int segment : {0, 1, 3}) {
        const auto& events = fixed_box.reversals_by_segment[segment];
        if (events.empty()) continue;
        if (events.size() != 2) {
            fixed_transient_contract = false;
            continue;
        }
        for (const auto& event : events) {
            fixed_transient_contract = fixed_transient_contract &&
                event.frame < segment * 120 + 24 &&
                event.command * event.source_error > 0.0f &&
                event.command * event.physical_error > 0.0f;
        }
        fixed_transient_contract = fixed_transient_contract &&
            events[0].command * events[0].world_velocity < 0.0f &&
            events[1].command * events[1].world_velocity > 0.0f;
    }
    for (int segment : {2, 4, 5}) {
        const auto& events = fixed_box.reversals_by_segment[segment];
        fixed_transient_contract = fixed_transient_contract && events.size() == 1;
        if (events.size() == 1) {
            fixed_transient_contract = fixed_transient_contract &&
                events.front().command * events.front().world_velocity > 0.0f;
        }
    }
    expect(fixed_transient_contract,
           "固定框仅允许一次有source/physical支撑且在原边界窗完成的减速纠偏对；"
           "恒速平台不得持续往返，真实反向只贡献一次变号");
    for (const Trace* trace : {&fixed_box, &pose_box}) {
        expect(trace->residual_role_frames > 0 && trace->execution_p_frames > 0 &&
                   trace->unseen_inventory_frames > 0 && trace->modelled_response_frames > 0,
               "两支必须非空覆盖实际残差角色、执行P、自身库存与维护M");
    }
    expect(fixed_box.error_p95 <= 12.0f &&
               fixed_box.base_second_p95 <= 1.5f &&
               fixed_box.base_second_p95 -
                       fixed_box.input_second_p95 <= 1.5f &&
               fixed_box.final_second_p95 <= 2.0f &&
               fixed_box.delay_second_p95 <= 0.001f &&
               fixed_box.boundary_base_second_p95 <= 3.0f &&
               fixed_box.boundary_final_second_p95 <= 4.0f &&
               fixed_transient_contract &&
               fixed_box.missed_true_reversals == 0 &&
               fixed_box.wrong_direction_commands_after_base_crossing == 0 &&
               fixed_box.maximum_high_speed_reverse_latency_frames <= 2 &&
               fixed_box.maximum_low_speed_reverse_latency_frames <= 2 &&
               fixed_box.maximum_reverse_zero_frames <= 2 &&
               fixed_box.legacy_reverse_state_frames == 0 &&
               fixed_box.modelled_response_frames > 0 &&
               fixed_box.source_phase_request_frames == 0 &&
               fixed_box.weighted_observer_frames == 0,
           "固定框双向变速闭环必须同时证明高速追赶、基础点连续和真实"
           "反向及时，误差P95/输入二阶P95/基础点二阶P95/最终点二阶P95/延迟二阶P95/"
           "边界基础二阶P95/边界最终二阶P95/全部反转/漏反转/过线后错向/"
           "高速反向延迟/低速反向延迟/反向零命令/source phase=" +
               std::to_string(fixed_box.error_p95) + "/" +
               std::to_string(fixed_box.input_second_p95) + "/" +
               std::to_string(fixed_box.base_second_p95) + "/" +
               std::to_string(fixed_box.final_second_p95) + "/" +
               std::to_string(fixed_box.delay_second_p95) + "/" +
               std::to_string(fixed_box.boundary_base_second_p95) + "/" +
               std::to_string(fixed_box.boundary_final_second_p95) + "/" +
               std::to_string(fixed_box.command_reversals) + "/" +
               std::to_string(fixed_box.missed_true_reversals) + "/" +
               std::to_string(
                   fixed_box.wrong_direction_commands_after_base_crossing) +
               "/" + std::to_string(
                   fixed_box.maximum_high_speed_reverse_latency_frames) +
               "/" + std::to_string(
                   fixed_box.maximum_low_speed_reverse_latency_frames) +
               "/" + std::to_string(fixed_box.maximum_reverse_zero_frames) +
               "/" + std::to_string(fixed_box.source_phase_request_frames) +
               "，首个反转=" +
               fixed_box.first_command_reversal_context);
    expect(pose_box.error_p95 <= 23.0f &&
               pose_box.base_second_p95 <= 4.25f &&
               pose_box.base_second_p95 -
                       pose_box.input_second_p95 <= 3.75f &&
               pose_box.final_second_p95 <= 5.0f &&
               pose_box.final_second_p95 -
                       pose_box.input_second_p95 <= 4.25f &&
               pose_box.delay_second_p95 <= 0.001f &&
               pose_box.boundary_base_second_p95 <= 6.0f &&
               pose_box.boundary_final_second_p95 <= 7.0f &&
               pose_box.command_reversals <= 30 &&
               pose_box.missed_true_reversals == 0 &&
               pose_box.wrong_direction_commands_after_base_crossing == 0 &&
               pose_box.maximum_high_speed_reverse_latency_frames <= 2 &&
               pose_box.maximum_low_speed_reverse_latency_frames <= 2 &&
               pose_box.maximum_reverse_zero_frames <= 2 &&
               pose_box.legacy_reverse_state_frames == 0 &&
               pose_box.modelled_response_frames > 0 &&
               pose_box.source_phase_request_frames == 0 &&
               pose_box.weighted_observer_frames == 0 &&
               pose_box.error_p95 - fixed_box.error_p95 <= 12.0f &&
               pose_box.base_second_p95 -
                       fixed_box.base_second_p95 <= 3.75f &&
               pose_box.final_second_p95 -
                       fixed_box.final_second_p95 <= 4.25f,
           "同一闭环叠加姿态形变后只能增加有界歧义，不能恢复"
           "高频泵振或阻塞真实反向，误差P95/输入二阶P95/基础点二阶P95/最终点二阶P95/"
           "延迟二阶P95/边界基础二阶P95/边界最终二阶P95/全部反转/漏反转/"
           "过线后错向/高速反向延迟/低速反向延迟/反向零命令/"
           "source phase/相对固定框误差增量/基础二阶增量/最终二阶增量=" +
               std::to_string(pose_box.error_p95) + "/" +
               std::to_string(pose_box.input_second_p95) + "/" +
               std::to_string(pose_box.base_second_p95) + "/" +
               std::to_string(pose_box.final_second_p95) + "/" +
               std::to_string(pose_box.delay_second_p95) + "/" +
               std::to_string(pose_box.boundary_base_second_p95) + "/" +
               std::to_string(pose_box.boundary_final_second_p95) + "/" +
               std::to_string(pose_box.command_reversals) + "/" +
               std::to_string(pose_box.missed_true_reversals) + "/" +
               std::to_string(
                   pose_box.wrong_direction_commands_after_base_crossing) +
               "/" + std::to_string(
                   pose_box.maximum_high_speed_reverse_latency_frames) +
               "/" + std::to_string(
                   pose_box.maximum_low_speed_reverse_latency_frames) +
               "/" + std::to_string(pose_box.maximum_reverse_zero_frames) +
               "/" + std::to_string(pose_box.source_phase_request_frames) +
               "/" +
               std::to_string(pose_box.error_p95 - fixed_box.error_p95) +
               "/" +
               std::to_string(pose_box.base_second_p95 -
                              fixed_box.base_second_p95) +
               "/" +
               std::to_string(pose_box.final_second_p95 -
                              fixed_box.final_second_p95) +
               "，首个反转=" +
               pose_box.first_command_reversal_context);
}

void test_vertical_shape_noise_does_not_stutter_horizontal_tracking() {
    constexpr int kActuationDelayFrames = 4;
    constexpr int kMotionPeriodFrames = 44;
    constexpr float kPi = 3.14159265358979323846f;
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 14.0f;
    config.acquisition_range_percent = 100.0f;
    config.body_aim_height_ratio = 0.50f;
    config.enable_prediction = false;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    Aim aim(config);
    std::array<int, kActuationDelayFrames> delayed_commands{};
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    float camera_x = 0.0f;
    int active_starvation_frames = 0;
    int maximum_starvation_frames = 0;
    int starvation_episodes = 0;
    int reverse_gate_frames = 0;
    std::vector<float> closed_loop_errors;

    for (int index = 0; index < 1320; ++index) {
        camera_x += delayed_commands[index % kActuationDelayFrames] /
            config.counts_per_pixel_x * 0.20f;
        delayed_commands[index % kActuationDelayFrames] = 0;
        // 44 帧周期对应本轮真机基础点 5.39 Hz 主峰；幅值按 ROI 比例
        // 表达。高度轮廓独立变化而水平宽度固定，专门验证 Y 形变不得
        // 冻结 X 位置后验。
        const float world_target_x = 320.0f * 0.10f * std::sin(
            2.0f * kPi * static_cast<float>(index) /
            static_cast<float>(kMotionPeriodFrames));
        const int height_phase_index = index % 26;
        const float height_phase = height_phase_index <= 13
            ? -1.0f + static_cast<float>(height_phase_index) *
                (2.0f / 13.0f)
            : 1.0f - static_cast<float>(height_phase_index - 13) *
                (2.0f / 13.0f);
        const float observed_x = 160.0f + world_target_x - camera_x;
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(
                static_cast<long long>(index) * 4167));
        frame.control_at =
            frame.captured_at + std::chrono::milliseconds(1);
        frame.lock_active = true;
        frame.detections = {body_box(
            observed_x,
            160.0f,
            42.0f,
            90.0f + height_phase * 1.8f)};
        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "周期往返闭环必须逐帧保留确认目标");
        if (!result.has_target) continue;

        const int command_x = result.has_command
            ? result.command.dx_counts : 0;
        if (result.has_command) {
            delayed_commands[index % kActuationDelayFrames] = command_x;
        }
        if (index < 120) continue;

        closed_loop_errors.push_back(std::fabs(world_target_x - camera_x));
        if (result.control.reverse_gate_blocked_x) {
            ++reverse_gate_frames;
        }
        const bool controller_requests_motion =
            std::fabs(result.control.desired_before_reverse_x_counts) >= 1.0f;
        const bool visible_error = std::fabs(
            result.target.base_aim_x - frame.control_center_x) >
            config.deadzone_pixels;
        if (controller_requests_motion && visible_error && command_x == 0) {
            if (active_starvation_frames == 0) {
                ++starvation_episodes;
            }
            ++active_starvation_frames;
            maximum_starvation_frames = std::max(
                maximum_starvation_frames, active_starvation_frames);
        } else {
            active_starvation_frames = 0;
        }
    }

    std::sort(closed_loop_errors.begin(), closed_loop_errors.end());
    const float error_p95 = closed_loop_errors[
        std::min(
            closed_loop_errors.size() - 1,
            static_cast<std::size_t>(closed_loop_errors.size() * 0.95f))];
    expect(maximum_starvation_frames <= 2 && reverse_gate_frames == 0 &&
               error_p95 <= 47.0f,
           "5.45 Hz 真机同构往返中，控制器已有非零需求时不得被反向"
           "判定切成连续停发片段，最长停发/停发episode/反向门帧/误差P95=" +
               std::to_string(maximum_starvation_frames) + "/" +
               std::to_string(starvation_episodes) + "/" +
               std::to_string(reverse_gate_frames) + "/" +
               std::to_string(error_p95));
}

void test_backend_completed_command_feedback_contract() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.smoothing = 1.0f;
    config.counts_per_pixel_x = 1.0f;
    config.counts_per_pixel_y = 1.0f;
    config.max_counts_per_frame = 100.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);

    AimFrame first = make_frame(1, base);
    first.control_at = base + std::chrono::milliseconds(1);
    first.lock_active = true;
    first.detections = {body(200.0f, 160.0f)};
    const AimResult first_result = aim.process(first);
    expect(first_result.status == AimStatus::SUCCESS &&
               first_result.has_command,
           "后端完成反馈契约必须先生成一条可发送命令");
    const auto first_backend_completed_at =
        first.control_at + std::chrono::microseconds(100);
    expect(!aim.record_backend_completed_command(
               first.sequence,
               first.control_at - std::chrono::microseconds(1),
               first_result.command.dx_counts,
               first_result.command.dy_counts),
           "实际完成时刻早于控制计算时刻必须拒绝");
    expect(!aim.record_backend_completed_command(
               first.sequence,
               first_backend_completed_at,
               first_result.command.dx_counts + 1,
               first_result.command.dy_counts),
           "非零后端完成命令与预计算命令不一致时必须拒绝");
    expect(aim.record_backend_completed_command(
               first.sequence,
               first_backend_completed_at,
               first_result.command.dx_counts,
               first_result.command.dy_counts),
           "Mouse 成功后必须按同一帧序号确认实际整数命令");
    expect(!aim.record_backend_completed_command(
               first.sequence,
               first_backend_completed_at,
               first_result.command.dx_counts,
               first_result.command.dy_counts),
           "同一帧后端完成命令不得重复确认");

    AimFrame second = make_frame(
        2, base + std::chrono::milliseconds(4));
    second.control_at = base + std::chrono::milliseconds(5);
    second.lock_active = true;
    second.detections = {body(200.0f, 160.0f)};
    const AimResult second_result = aim.process(second);
    expect(second_result.has_command &&
               aim.record_backend_completed_command(
                   second.sequence,
                   second.control_at + std::chrono::microseconds(100),
                   0,
                   0),
           "Mouse 失败或二次安全门拒绝时必须把预计算命令确认为零");
    expect(!aim.record_backend_completed_command(
               999,
               second.control_at + std::chrono::microseconds(200),
               0,
               0),
           "不存在的帧序号不得写入命令历史");
}

void test_backend_completed_delay_inventory_changes_tracking_reversal_response() {
    constexpr float kFrameSeconds = 1.0f / 240.0f;
    constexpr float kObservedRoundTripHz = 8.0f;
    constexpr int kFrameCount = 360;
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 2.25f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 14.0f;
    config.acquisition_range_percent = 100.0f;
    config.enable_prediction = false;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;

    Aim completed_history(config);
    Aim rejected_history(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    int opposed_inventory_frames = 0;
    int history_shaping_frames = 0;
    int quantized_response_difference_frames = 0;
    int historical_inventory_reversal_events = 0;
    int previous_completed_sign = 0;
    int input_direction = 0;
    int awaiting_direction = 0;
    int input_reversals = 0;
    int answered_reversals = 0;
    std::chrono::steady_clock::time_point reversal_source_at{};


    for (int index = 0; index < kFrameCount; ++index) {
        const float elapsed_seconds = index * kFrameSeconds;
        const float observed_error = 12.0f * std::sin(
            2.0f * 3.14159265358979323846f * kObservedRoundTripHz *
            elapsed_seconds);
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(
                static_cast<long long>(elapsed_seconds * 1000000.0f)));
        frame.control_at = frame.captured_at + std::chrono::milliseconds(1);
        frame.lock_active = true;
        frame.detections = {body(160.0f + observed_error, 160.0f)};

        const AimResult completed_result = completed_history.process(frame);
        const AimResult rejected_result = rejected_history.process(frame);
        expect(completed_result.status == AimStatus::SUCCESS &&
                   completed_result.has_target &&
                   rejected_result.status == AimStatus::SUCCESS &&
                   rejected_result.has_target,
               "delayed-command 反事实每帧都必须保留同一公开目标");

        const int completed_command = completed_result.has_command
            ? completed_result.command.dx_counts : 0;
        const int rejected_command = rejected_result.has_command
            ? rejected_result.command.dx_counts : 0;
        const float pending_x =
            completed_result.control.pending_net_x_counts;
        if (pending_x * observed_error < 0.0f) {
            ++opposed_inventory_frames;
            if (std::fabs(
                    completed_result.control.feedforward_x_counts -
                    rejected_result.control.feedforward_x_counts) >
                0.0001f) {
                ++history_shaping_frames;
            }
            if (completed_command != rejected_command) {
                ++quantized_response_difference_frames;
            }
        }

        const auto& control = completed_result.control;
        const float base_error =
            completed_result.target.base_aim_x - frame.control_center_x;
        expect(std::isfinite(control.desired_x_counts) &&
                   std::isfinite(control.execution_proportional_x_counts) &&
                   std::isfinite(base_error) &&
                   completed_command * base_error >= 0.0f &&
                   std::hypot(static_cast<float>(completed_command),
                              static_cast<float>(completed_result.command.dy_counts)) <=
                       config.max_counts_per_frame,
               "库存反向回归逐帧保持有限请求、当前基础点方向和二维cap");
        const int current_input_direction = observed_error > 0.0f
            ? 1 : (observed_error < 0.0f ? -1 : 0);
        if (current_input_direction != 0 && input_direction != 0 &&
            current_input_direction != input_direction) {
            expect(awaiting_direction == 0,
                   "输入下次换向前必须已响应上次换向");
            ++input_reversals;
            awaiting_direction = current_input_direction;
            reversal_source_at = frame.captured_at;
        }
        if (current_input_direction != 0) {
            input_direction = current_input_direction;
        }
        if (awaiting_direction != 0) {
            const double response_ms =
                std::chrono::duration<double, std::milli>(
                    frame.captured_at - reversal_source_at).count();
            expect(response_ms <= config.control_delay_ms,
                   "已观测到的输入换向必须在配置控制延迟内得到真实整数响应");
            if (completed_command * awaiting_direction > 0) {
                expect(completed_command * observed_error > 0.0f &&
                           completed_command * base_error > 0.0f &&
                           control.residual_role_x &&
                           completed_command *
                               control.execution_proportional_x_counts > 0.0f,
                       "新向整数响应必须获得当前raw/base及执行P支持");
                ++answered_reversals;
                awaiting_direction = 0;
            }
        }
        const int completed_sign = completed_command > 0
            ? 1 : (completed_command < 0 ? -1 : 0);
        if (completed_sign != 0) {
            if (previous_completed_sign != 0 &&
                completed_sign != previous_completed_sign &&
                pending_x * static_cast<float>(previous_completed_sign) >
                    0.0f) {
                ++historical_inventory_reversal_events;
            }
            previous_completed_sign = completed_sign;
        }

        const auto backend_completed_at =
            frame.control_at + std::chrono::microseconds(100);
        if (completed_result.has_command) {
            expect(completed_history.record_backend_completed_command(
                       frame.sequence, backend_completed_at,
                       completed_result.command.dx_counts,
                       completed_result.command.dy_counts),
                   "delayed-command 夹具必须写入真实后端完成命令");
        }
        if (rejected_result.has_command) {
            expect(rejected_history.record_backend_completed_command(
                       frame.sequence, backend_completed_at, 0, 0),
                   "反事实必须把同一预计算命令确认为未实际执行");
        }
    }

    const float historical_round_trip_hz =
        historical_inventory_reversal_events /
        (2.0f * kFrameCount * kFrameSeconds);
    expect(opposed_inventory_frames >= 12,
           "delayed-command 夹具必须稳定覆盖当前误差已换边、15 ms 窗内"
           "仍有旧向 backend-completed 库存，实际帧数=" +
               std::to_string(opposed_inventory_frames));
    expect(input_reversals > 0 && answered_reversals == input_reversals &&
               awaiting_direction == 0,
           "非空输入换向必须全部收到有限时域内的新向整数响应");
    expect(history_shaping_frames > 0,
           "同一图像误差下，窗内旧向 backend-completed 历史必须继续"
           "连续回写控制状态；旧向库存不能否决当前观测支持的新向纠偏；"
           "最终整数命令可以因量化保持相同。旧向库存帧/连续状态差异帧/"
           "整数命令差异帧/历史旧库存内换向/对应往返Hz=" +
               std::to_string(opposed_inventory_frames) + "/" +
               std::to_string(history_shaping_frames) + "/" +
               std::to_string(quantized_response_difference_frames) + "/" +
               std::to_string(historical_inventory_reversal_events) + "/" +
               std::to_string(historical_round_trip_hz));
}

void test_faster_closing_slope_continuously_reduces_tracking_request() {
    constexpr int kWarmupFrames = 40;
    constexpr int kFrameCount = kWarmupFrames + 2;
    constexpr auto kFrameStep = std::chrono::microseconds(4167);
    constexpr float kWarmupError = 6.0f;
    constexpr float kCurrentError = 1.5f;
    constexpr float kStationaryPreviousError = kCurrentError;
    constexpr float kFasterClosingPreviousError = 2.25f;
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 2.25f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 14.0f;
    config.acquisition_range_percent = 100.0f;
    config.enable_prediction = false;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;

    struct Sample {
        AimResult previous;
        AimResult current;
        int valid_frames = 0;
        int completed_frames = 0;
    };
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    const auto run_case = [&](float previous_error) {
        Aim aim(config);
        Sample sample;
        for (int index = 0; index < kFrameCount; ++index) {
            const float error = index < kWarmupFrames
                ? kWarmupError
                : (index == kWarmupFrames ? previous_error : kCurrentError);
            AimFrame frame = make_frame(
                static_cast<std::uint64_t>(index + 1),
                base + kFrameStep * index);
            frame.control_at = frame.captured_at +
                std::chrono::milliseconds(1);
            frame.control_center_x = 180.0f - error;
            frame.lock_active = true;
            // 身体中心 Y=172 时，默认 0.35 高度的基础点恰为 160，
            // 使成对夹具只改变 X 图像误差。
            frame.detections = {body(180.0f, 172.0f)};
            const AimResult result = aim.process(frame);
            expect(std::isfinite(result.control.desired_x_counts) &&
                       result.command.dx_counts * error >= 0.0f &&
                       result.command.dy_counts == 0 &&
                       std::hypot(static_cast<float>(result.command.dx_counts),
                                  static_cast<float>(result.command.dy_counts)) <=
                           config.max_counts_per_frame,
                   "逐帧有限请求、当前X方向、Y零、二维cap不变");

            if (result.status == AimStatus::SUCCESS && result.has_target &&
                result.control.evaluated) {
                ++sample.valid_frames;
            }
            if (index == kWarmupFrames) sample.previous = result;
            if (index == kFrameCount - 1) {
                sample.current = result;
                continue;
            }
            if (result.has_command && aim.record_backend_completed_command(
                    frame.sequence,
                    frame.control_at + std::chrono::microseconds(100),
                    result.command.dx_counts,
                    result.command.dy_counts)) {
                ++sample.completed_frames;
            }
        }
        return sample;
    };

    const Sample stationary = run_case(kStationaryPreviousError);
    const Sample faster_closing = run_case(kFasterClosingPreviousError);
    const auto base_error_x = [](const AimResult& result,
                                 float control_center_x) {
        return result.target.base_aim_x - control_center_x;
    };
    const float stationary_previous_error = base_error_x(
        stationary.previous, 180.0f - kStationaryPreviousError);
    const float faster_previous_error = base_error_x(
        faster_closing.previous, 180.0f - kFasterClosingPreviousError);
    const float stationary_current_error = base_error_x(
        stationary.current, 180.0f - kCurrentError);
    const float faster_current_error = base_error_x(
        faster_closing.current, 180.0f - kCurrentError);

    expect(stationary.valid_frames == kFrameCount &&
               faster_closing.valid_frames == kFrameCount &&
               stationary.completed_frames > 0 &&
               stationary.completed_frames ==
                   faster_closing.completed_frames,
           "closing-slope 成对夹具必须逐帧保留同一公开目标、控制求值和"
           "相同且非空的 backend-completed 整数序列；误差反馈量化允许"
           "浮点请求由间隔脉冲表示，帧/完成=" +
               std::to_string(stationary.valid_frames) + "/" +
               std::to_string(faster_closing.valid_frames) + "/" +
               std::to_string(stationary.completed_frames) + "/" +
               std::to_string(faster_closing.completed_frames));
    expect(std::fabs(stationary_current_error - faster_current_error) <
                   0.0001f &&
               std::fabs(stationary_current_error - kCurrentError) <
                   0.0001f &&
               std::fabs(stationary_previous_error -
                         stationary_current_error) < 0.0001f &&
               faster_previous_error > faster_current_error,
           "成对序列最终基础误差必须相同，且只由第二条序列提供朝零闭合"
           "斜率，前帧/当前误差=" +
               std::to_string(stationary_previous_error) + "/" +
               std::to_string(faster_previous_error) + "/" +
               std::to_string(stationary_current_error) + "/" +
               std::to_string(faster_current_error));
    expect(stationary.current.range_locked &&
               faster_closing.current.range_locked &&
               stationary.current.range_allows_control &&
               faster_closing.current.range_allows_control &&
               stationary.current.target.track_id ==
                   faster_closing.current.target.track_id &&
               std::fabs(stationary.current.target.base_aim_x -
                         faster_closing.current.target.base_aim_x) < 0.0001f &&
               std::fabs(stationary.current.target.base_aim_y -
                         faster_closing.current.target.base_aim_y) < 0.0001f &&
               std::fabs(stationary.current.target.x1 -
                         faster_closing.current.target.x1) < 0.0001f &&
               std::fabs(stationary.current.target.x2 -
                         faster_closing.current.target.x2) < 0.0001f &&
               std::fabs(stationary.current.control.controller_dt_ms -
                         faster_closing.current.control.controller_dt_ms) <
                   0.0001f,
           "closing-slope 分叉不得改变锁定、目标/锚点身份、框几何或真实 dt，"
           "track/base/dt=" +
               std::to_string(stationary.current.target.track_id) + "/" +
               std::to_string(faster_closing.current.target.track_id) +
               "/" +
               std::to_string(stationary.current.target.base_aim_x) + "/" +
               std::to_string(faster_closing.current.target.base_aim_x) +
               "/" +
               std::to_string(
                   stationary.current.control.controller_dt_ms) + "/" +
               std::to_string(
                   faster_closing.current.control.controller_dt_ms));
    expect(std::fabs(stationary.current.control.proportional_x_counts) < 0.0001f &&
               std::fabs(faster_closing.current.control.proportional_x_counts) < 0.0001f,
           "当前同死区source P保持为零");
    // 前帧导数不同会通过实际抗饱和改变R和滤波历史，不再假定两者相等。
    const float stationary_slope =
        stationary.current.control.error_derivative_x_source_pixels_per_second;
    const float faster_slope =
        faster_closing.current.control.error_derivative_x_source_pixels_per_second;
    std::cout << "R/filtered=" << stationary.current.control.feedforward_x_counts << "/"
              << faster_closing.current.control.feedforward_x_counts << "/"
              << stationary.current.control.filtered_x_counts << "/"
              << faster_closing.current.control.filtered_x_counts << " slope="
              << stationary_slope << "/" << faster_slope << " desired="
              << stationary.current.control.desired_x_counts << "/"
              << faster_closing.current.control.desired_x_counts << '\n';
    expect(std::isfinite(stationary_slope) && std::isfinite(faster_slope) &&
               faster_slope < stationary_slope && faster_slope < 0.0f,
           "控制中心闭合变化必须产生更负的有限误差斜率证据");
    const auto& slow = stationary.current.control;
    const auto& fast = faster_closing.current.control;
    const float slow_d = slow.filtered_x_counts + slow.modelled_response_x_counts - slow.desired_x_counts;
    const float fast_d = fast.filtered_x_counts + fast.modelled_response_x_counts - fast.desired_x_counts;
    expect(slow.residual_role_x && fast.residual_role_x &&
               slow.controller_dt_ms > 0.0f && fast.controller_dt_ms > 0.0f &&
               std::fabs(slow.modelled_response_x_counts - fast.modelled_response_x_counts) < 0.0001f &&
               std::fabs(slow.filtered_x_counts - fast.filtered_x_counts) < 0.0001f &&
               std::fabs(slow.execution_unseen_command_x_counts - fast.execution_unseen_command_x_counts) < 0.0001f,
           "独立 closing 对照必须保留相同实际 M、扣前 PI 与未见库存，不要求 M 为零");
    expect(std::isfinite(slow_d) && std::isfinite(fast_d) &&
               slow_d >= 0.0f && fast_d > slow_d &&
               fast_d <= fast.filtered_x_counts + fast.modelled_response_x_counts,
           "相同扣前总请求下，更快闭合必须增加实际 D 消费且不能越过零");
    expect(std::fabs(stationary.current.control.pending_net_x_counts -
                     faster_closing.current.control.pending_net_x_counts) <
                   0.0001f &&
               std::fabs(stationary.current.control.pending_absolute_x_counts -
                         faster_closing.current.control.
                             pending_absolute_x_counts) < 0.0001f &&
               stationary.current.control.pending_net_x_counts > 0.0f &&
               stationary.current.control.pending_absolute_x_counts > 0.0f,
           "成对序列必须保留相同且非零的 15 ms backend-completed 库存，"
           "net/absolute=" +
               std::to_string(
                   stationary.current.control.pending_net_x_counts) + "/" +
               std::to_string(
                   faster_closing.current.control.pending_net_x_counts) +
               "/" +
               std::to_string(
                   stationary.current.control.pending_absolute_x_counts) +
               "/" +
               std::to_string(
                   faster_closing.current.control.pending_absolute_x_counts));
    expect(stationary.current.control.desired_x_counts > 0.0f &&
               faster_closing.current.control.desired_x_counts >= 0.0f,
           "closing-slope 阻尼只能收缩当前误差同向请求，不得自行反向，"
           "静止/闭合请求=" +
               std::to_string(
                   stationary.current.control.desired_x_counts) + "/" +
               std::to_string(
                   faster_closing.current.control.desired_x_counts));
    expect(std::fabs(faster_closing.current.control.desired_x_counts) <
               std::fabs(stationary.current.control.desired_x_counts),
           "最终误差、当前source P与 backend-completed 库存等价时，"
           "更快朝零闭合必须连续减小 X 请求幅值，静止/闭合请求=" +
               std::to_string(
                   stationary.current.control.desired_x_counts) + "/" +
               std::to_string(
                   faster_closing.current.control.desired_x_counts));
}

void test_backend_completion_changes_execution_budget_without_extra_taper() {
    constexpr int kWarmupFrames = 40;
    constexpr int kFrameCount = kWarmupFrames + 2;
    constexpr auto kFrameStep = std::chrono::microseconds(4167);
    constexpr float kWarmupError = 6.0f;
    constexpr float kPreviousError = 2.25f;
    constexpr float kCurrentError = 1.5f;
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 2.25f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 14.0f;
    config.acquisition_range_percent = 100.0f;
    config.enable_prediction = false;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;

    struct Sample {
        AimResult previous;
        AimResult current;
        int valid_frames = 0;
        int completed_frames = 0;
    };
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    const auto run_case = [&](bool complete_previous_command) {
        Aim aim(config);
        Sample sample;
        for (int index = 0; index < kFrameCount; ++index) {
            const float error = index < kWarmupFrames
                ? kWarmupError
                : (index == kWarmupFrames ? kPreviousError : kCurrentError);
            AimFrame frame = make_frame(
                static_cast<std::uint64_t>(index + 1),
                base + kFrameStep * index);
            frame.control_at = frame.captured_at +
                std::chrono::milliseconds(1);
            frame.control_center_x = 180.0f - error;
            frame.lock_active = true;
            frame.detections = {body(180.0f, 172.0f)};
            const AimResult result = aim.process(frame);
            if (result.status == AimStatus::SUCCESS && result.has_target &&
                result.control.evaluated) {
                ++sample.valid_frames;
            }
            if (index == kWarmupFrames) sample.previous = result;
            if (index == kFrameCount - 1) {
                sample.current = result;
                continue;
            }
            if (result.has_command) {
                const bool keep_previous = index != kWarmupFrames ||
                    complete_previous_command;
                expect(aim.record_backend_completed_command(
                           frame.sequence,
                           frame.control_at + std::chrono::microseconds(100),
                           keep_previous ? result.command.dx_counts : 0,
                           keep_previous ? result.command.dy_counts : 0),
                       "same-direction 反事实必须逐帧确认同一预计算命令");
                ++sample.completed_frames;
            }
        }
        return sample;
    };

    const Sample completed = run_case(true);
    const Sample rejected = run_case(false);
    expect(completed.valid_frames == kFrameCount &&
               rejected.valid_frames == kFrameCount &&
               completed.completed_frames > 0 &&
               completed.completed_frames == rejected.completed_frames,
           "same-direction 成对夹具必须逐帧保留公开目标、控制求值和"
           "相同且非空的 backend completion 整数序列；误差反馈量化"
           "允许浮点请求由间隔脉冲表示，帧/完成=" +
               std::to_string(completed.valid_frames) + "/" +
               std::to_string(rejected.valid_frames) + "/" +
               std::to_string(completed.completed_frames) + "/" +
               std::to_string(rejected.completed_frames));
    expect(completed.previous.has_command &&
               rejected.previous.has_command &&
               completed.previous.command.dx_counts > 0 &&
               completed.previous.command.dx_counts ==
                   rejected.previous.command.dx_counts,
           "分叉前一帧必须产生相同且朝当前误差的非零 X 命令，completed/"
           "rejected=" +
               std::to_string(completed.previous.command.dx_counts) + "/" +
               std::to_string(rejected.previous.command.dx_counts));
    expect(completed.current.target.track_id ==
                   rejected.current.target.track_id &&
               std::fabs(completed.current.target.base_aim_x -
                         rejected.current.target.base_aim_x) < 0.0001f &&
               std::fabs(completed.current.target.base_aim_y -
                         rejected.current.target.base_aim_y) < 0.0001f &&
               std::fabs(completed.current.control.proportional_x_counts -
                         rejected.current.control.proportional_x_counts) <
                   0.0001f &&
               std::fabs(completed.current.control.feedforward_x_counts -
                         rejected.current.control.feedforward_x_counts) <
                   0.0001f,
           "成对分叉只能改变当前 15 ms 窗内同向完成库存，不得改变目标、"
           "基础点、source P 或当前 R 状态");
    expect(completed.current.control.pending_net_x_counts >
                   rejected.current.control.pending_net_x_counts &&
               completed.current.control.pending_net_x_counts > 0.0f,
           "completed 分支必须比 rejected 分支多一项当前误差同向库存，"
           "completed/rejected=" +
               std::to_string(
                   completed.current.control.pending_net_x_counts) + "/" +
               std::to_string(
                   rejected.current.control.pending_net_x_counts));
    expect(completed.current.control.desired_x_counts > 0.0f &&
               rejected.current.control.desired_x_counts > 0.0f,
           "成对分支的当前 X 请求都必须保持误差同向，不得自行生成反向，"
           "completed/rejected=" +
               std::to_string(
                   completed.current.control.desired_x_counts) + "/" +
               std::to_string(rejected.current.control.desired_x_counts));
    const auto& done = completed.current.control;
    const auto& drop = rejected.current.control;
    const float done_d = done.filtered_x_counts + done.modelled_response_x_counts - done.desired_x_counts;
    const float drop_d = drop.filtered_x_counts + drop.modelled_response_x_counts - drop.desired_x_counts;
    expect(std::fabs(done.execution_unseen_command_x_counts - drop.execution_unseen_command_x_counts -
                     completed.previous.command.dx_counts) < 0.0001f &&
               done.execution_proportional_x_counts < drop.execution_proportional_x_counts &&
               done.filtered_x_counts <= drop.filtered_x_counts,
           "真实完成差必须进入未见库存和执行 P，再影响实际获准 PI 额度");
    expect(std::fabs(done.modelled_response_x_counts - drop.modelled_response_x_counts) < 0.0001f &&
               std::isfinite(done_d) && std::isfinite(drop_d) && done_d >= 0.0f && drop_d >= 0.0f &&
               std::fabs(done_d - drop_d) < 0.0001f &&
               std::fabs((done.desired_x_counts - drop.desired_x_counts) -
                         (done.filtered_x_counts - drop.filtered_x_counts)) < 0.0001f &&
               !done.closing_response_tapered_x && !drop.closing_response_tapered_x,
           "同 M、R 和实际 D 下，完成事件只经位置 PI 改变总请求，不得额外 taper");
    for (const auto* result : {&completed.current, &rejected.current}) {
        expect(std::isfinite(result->control.desired_x_counts) &&
                   result->command.dx_counts >= 0 &&
                   std::hypot(static_cast<float>(result->command.dx_counts),
                              static_cast<float>(result->command.dy_counts)) <= config.max_counts_per_frame + 0.001f,
               "完成分叉仍须保持有限、当前同向整数和二维上限");
    }
}

void test_fixed_scene_replay_does_not_amplify_horizontal_observation() {
    using aim_fixed_scene_replay_fixture::kMeasurementStart;
    using aim_fixed_scene_replay_fixture::kObservations;

    AimConfig config;
    config.high_confidence = 0.25f;
    config.low_confidence = 0.10f;
    config.min_confirmed_hits = 2;
    config.acquisition_range_percent = 90.0f;
    config.body_aim_height_ratio = 0.35f;
    config.body_aim_range_percent = 50.0f;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.400f;
    config.max_counts_per_frame = 14.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = false;
    Aim aim(config);
    const auto started_at =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    std::vector<float> observation_x_differences;
    std::vector<float> track_x_differences;
    std::vector<float> base_x_differences;
    std::vector<float> observation_y_differences;
    std::vector<float> base_y_differences;
    struct ReplayDifference {
        std::size_t index = 0;
        float observation_x = 0.0f;
        float track_x = 0.0f;
        float base_x = 0.0f;
        float velocity_x = 0.0f;
    };
    std::vector<ReplayDifference> replay_differences;
    float previous_observation_x = 0.0f;
    float previous_observation_y = 0.0f;
    float previous_track_x = 0.0f;
    float previous_base_x = 0.0f;
    float previous_base_y = 0.0f;

    for (std::size_t index = 0; index < kObservations.size(); ++index) {
        const auto& observation = kObservations[index];
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            started_at + std::chrono::microseconds(
                static_cast<long long>(index) * 4167));
        frame.control_at = frame.captured_at + std::chrono::microseconds(
            static_cast<long long>(observation.observation_age_ms * 1000.0f));
        frame.lock_active = true;
        frame.detections = {{observation.x1,
                             observation.y1,
                             observation.x2,
                             observation.y2,
                             0.9f,
                             0}};
        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS,
               "固定场景真实 Observation 回放必须逐帧处理成功");
        if (!result.has_target) continue;
        expect_current_horizontal_base(result, "固定场景真实回放");
        if (result.has_command) {
            expect(aim.record_backend_completed_command(
                       frame.sequence,
                       frame.control_at + std::chrono::microseconds(400),
                       result.command.dx_counts,
                       result.command.dy_counts),
                   "固定场景真实回放必须沿公开 seam 记录整数完成命令");
        }
        const float observation_x =
            (observation.x1 + observation.x2) * 0.5f;
        const float observation_y =
            (observation.y1 + observation.y2) * 0.5f;
        const float track_x =
            (result.target.x1 + result.target.x2) * 0.5f;
        if (index > kMeasurementStart) {
            observation_x_differences.push_back(
                std::fabs(observation_x - previous_observation_x));
            track_x_differences.push_back(
                std::fabs(track_x - previous_track_x));
            base_x_differences.push_back(
                std::fabs(result.target.base_aim_x - previous_base_x));
            observation_y_differences.push_back(
                std::fabs(observation_y - previous_observation_y));
            base_y_differences.push_back(
                std::fabs(result.target.base_aim_y - previous_base_y));
            replay_differences.push_back({
                index,
                observation_x - previous_observation_x,
                track_x - previous_track_x,
                result.target.base_aim_x - previous_base_x,
                result.target.velocity_x});
        }
        previous_observation_x = observation_x;
        previous_observation_y = observation_y;
        previous_track_x = track_x;
        previous_base_x = result.target.base_aim_x;
        previous_base_y = result.target.base_aim_y;
    }

    const auto percentile = [](std::vector<float> values, float quantile) {
        std::sort(values.begin(), values.end());
        const float position = quantile * (values.size() - 1);
        const std::size_t lower = static_cast<std::size_t>(
            std::floor(position));
        const std::size_t upper = static_cast<std::size_t>(
            std::ceil(position));
        const float fraction = position - static_cast<float>(lower);
        return values[lower] * (1.0f - fraction) +
            values[upper] * fraction;
    };
    const float observation_x_p95 =
        percentile(observation_x_differences, 0.95f);
    const float track_x_p95 = percentile(track_x_differences, 0.95f);
    const float base_x_p95 = percentile(base_x_differences, 0.95f);
    const float observation_y_p95 =
        percentile(observation_y_differences, 0.95f);
    const float base_y_p95 = percentile(base_y_differences, 0.95f);
    auto largest_base_differences = replay_differences;
    std::sort(
        largest_base_differences.begin(), largest_base_differences.end(),
        [](const ReplayDifference& left, const ReplayDifference& right) {
            return std::fabs(left.base_x) > std::fabs(right.base_x);
        });
    std::ostringstream replay_spikes;
    const std::size_t reported_spikes = std::min<std::size_t>(
        5, largest_base_differences.size());
    for (std::size_t index = 0; index < reported_spikes; ++index) {
        const auto& difference = largest_base_differences[index];
        replay_spikes << " [i=" << difference.index
                      << ",obs=" << difference.observation_x
                      << ",track=" << difference.track_x
                      << ",base=" << difference.base_x
                      << ",vx=" << difference.velocity_x << ']';
    }
    expect(observation_x_differences.size() ==
               kObservations.size() - kMeasurementStart - 1 &&
               track_x_p95 <= observation_x_p95 + 0.02f,
           "真实回放 fixture 必须覆盖原始 X 往返，且 Track 本身不放大 "
           "Observation，frames/Observation/Track P95=" +
               std::to_string(observation_x_differences.size()) + "/" +
               std::to_string(observation_x_p95) + "/" +
               std::to_string(track_x_p95));
    expect(std::fabs(base_x_p95 - track_x_p95) <= 0.0001f,
           "固定场景公开 base X 必须逐帧等于当前 Track 锚点，不得再由"
           "历史 reference 新增相位；Observation/Track/base P95=" +
               std::to_string(observation_x_p95) + "/" +
               std::to_string(track_x_p95) + "/" +
               std::to_string(base_x_p95) +
               "，最大跳变=" + replay_spikes.str());
    expect(base_y_p95 <= observation_y_p95,
           "X-only green 必须保留 Y 起跳/腾空/落地连续性，Observation/base "
           "Y P95=" + std::to_string(observation_y_p95) + "/" +
               std::to_string(base_y_p95));
    std::cout << "固定场景公开回放 P95: Observation/Track/base X="
              << observation_x_p95 << '/' << track_x_p95 << '/'
              << base_x_p95 << "，Observation/base Y="
              << observation_y_p95 << '/' << base_y_p95 << '\n';
}

void test_static_closed_loop_replay_does_not_repeat_horizontal_commands() {
    using aim_static_closed_loop_replay_fixture::kMeasurementStart;
    using aim_static_closed_loop_replay_fixture::kObservations;

    AimConfig config;
    config.high_confidence = 0.25f;
    config.low_confidence = 0.10f;
    config.min_confirmed_hits = 2;
    config.acquisition_range_percent = 90.0f;
    config.body_aim_height_ratio = 0.35f;
    config.body_aim_range_percent = 50.0f;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.400f;
    config.max_counts_per_frame = 14.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = false;
    Aim aim(config);

    const auto started_at =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    auto control_at = started_at;
    int previous_nonzero_direction = 0;
    int command_direction_reversals = 0;
    int absolute_x_commands = 0;
    int command_direction_violations = 0;
    std::vector<float> observation_x_differences;
    std::vector<float> base_x_differences;
    std::vector<float> observation_y_differences;
    std::vector<float> base_y_differences;
    float previous_observation_x = 0.0f;
    float previous_observation_y = 0.0f;
    float previous_base_x = 0.0f;
    float previous_base_y = 0.0f;

    for (std::size_t index = 0; index < kObservations.size(); ++index) {
        const auto& observation = kObservations[index];
        if (index != 0) {
            control_at += std::chrono::nanoseconds(
                static_cast<long long>(observation.controller_dt_ms *
                                       1000000.0f));
        }
        const auto captured_at = control_at - std::chrono::nanoseconds(
            static_cast<long long>(observation.observation_age_ms *
                                   1000000.0f));
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1), captured_at);
        frame.control_at = control_at;
        frame.lock_active = true;
        frame.detections = {{observation.x1,
                             observation.y1,
                             observation.x2,
                             observation.y2,
                             0.9f,
                             0}};
        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS,
               "静态闭环真实 Observation 必须逐帧经公开 Aim seam 成功处理，"
               "index/status=" + std::to_string(index) + "/" +
                   std::to_string(static_cast<int>(result.status)));
        if (!result.has_target) continue;
        expect_current_horizontal_base(result, "静态闭环真实回放");
        if (result.has_command) {
            expect(aim.record_backend_completed_command(
                       frame.sequence,
                       frame.control_at + std::chrono::microseconds(
                           static_cast<long long>(
                               observation.backend_completion_ms *
                               1000.0f)),
                       result.command.dx_counts,
                       result.command.dy_counts),
                   "静态闭环回放必须写回同序列的公开整数完成命令");
        }

        const float observation_x =
            (observation.x1 + observation.x2) * 0.5f;
        const float observation_y =
            (observation.y1 + observation.y2) * 0.5f;
        if (index > kMeasurementStart) {
            observation_x_differences.push_back(
                std::fabs(observation_x - previous_observation_x));
            base_x_differences.push_back(
                std::fabs(result.target.base_aim_x - previous_base_x));
            observation_y_differences.push_back(
                std::fabs(observation_y - previous_observation_y));
            base_y_differences.push_back(
                std::fabs(result.target.base_aim_y - previous_base_y));
            absolute_x_commands += std::abs(result.command.dx_counts);
            if (result.has_command) {
                const float error_x = result.target.aim_x -
                    frame.control_center_x;
                const float error_y = result.target.aim_y -
                    frame.control_center_y;
                const float command_dot_error =
                    result.command.dx_counts * error_x +
                    result.command.dy_counts * error_y;
                const float command_magnitude = std::hypot(
                    static_cast<float>(result.command.dx_counts),
                    static_cast<float>(result.command.dy_counts));
                if (command_dot_error <= 0.0f ||
                    command_magnitude > config.max_counts_per_frame + 0.001f) {
                    ++command_direction_violations;
                }
            }
            const int direction = result.command.dx_counts > 0
                ? 1 : (result.command.dx_counts < 0 ? -1 : 0);
            if (direction != 0) {
                if (previous_nonzero_direction != 0 &&
                    direction != previous_nonzero_direction) {
                    ++command_direction_reversals;
                }
                previous_nonzero_direction = direction;
            }
        }
        previous_observation_x = observation_x;
        previous_observation_y = observation_y;
        previous_base_x = result.target.base_aim_x;
        previous_base_y = result.target.base_aim_y;
    }

    const auto percentile = [](std::vector<float> values, float quantile) {
        std::sort(values.begin(), values.end());
        const float position = quantile * (values.size() - 1);
        const std::size_t lower = static_cast<std::size_t>(
            std::floor(position));
        const std::size_t upper = static_cast<std::size_t>(
            std::ceil(position));
        const float fraction = position - static_cast<float>(lower);
        return values[lower] * (1.0f - fraction) +
            values[upper] * fraction;
    };
    const float observation_x_p95 =
        percentile(observation_x_differences, 0.95f);
    const float base_x_p95 = percentile(base_x_differences, 0.95f);
    const float observation_y_p95 =
        percentile(observation_y_differences, 0.95f);
    const float base_y_p95 = percentile(base_y_differences, 0.95f);
    expect(base_x_p95 <= observation_x_p95 &&
               base_y_p95 <= observation_y_p95,
           "静态闭环新 red 必须保留既有 base 不放大 Observation 的 X/Y "
           "前提，Observation/base P95 X/Y=" +
               std::to_string(observation_x_p95) + "/" +
               std::to_string(base_x_p95) + "/" +
               std::to_string(observation_y_p95) + "/" +
               std::to_string(base_y_p95));
    expect(command_direction_violations == 0,
           "旧闭环录制只能验证当前 feature 的命令方向与 14-count 安全域，"
           "不能要求新 reference 在反事实回放中复制旧命令总量；"
           "反向/绝对命令/方向违规/Observation-base P95=" +
               std::to_string(command_direction_reversals) + "/" +
               std::to_string(absolute_x_commands) + "/" +
               std::to_string(command_direction_violations) + "/" +
               std::to_string(observation_x_p95) + "/" +
               std::to_string(base_x_p95));
    std::cout << "静态闭环公开回放: X命令反向/绝对量="
              << command_direction_reversals << '/' << absolute_x_commands
              << "，方向违规=" << command_direction_violations
              << "，Observation/base P95 X=" << observation_x_p95 << '/'
              << base_x_p95 << "，Y=" << observation_y_p95 << '/'
              << base_y_p95 << '\n';
}

void test_latest_static_replay_does_not_amplify_horizontal_base() {
    using aim_latest_static_replay_fixture::kAimFromHead;
    using aim_latest_static_replay_fixture::kMeasurementStart;
    using aim_latest_static_replay_fixture::kObservations;

    AimConfig config;
    config.high_confidence = 0.25f;
    config.low_confidence = 0.10f;
    config.min_confirmed_hits = 2;
    config.acquisition_range_percent = 90.0f;
    config.body_aim_height_ratio = 0.35f;
    config.body_aim_range_percent = 50.0f;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.400f;
    config.max_counts_per_frame = 14.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = false;
    Aim aim(config);

    auto control_at =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    std::vector<float> observation_x_differences;
    std::vector<float> base_x_differences;
    std::vector<float> observation_y_differences;
    std::vector<float> base_y_differences;
    float previous_observation_x = 0.0f;
    float previous_observation_y = 0.0f;
    float previous_base_x = 0.0f;
    float previous_base_y = 0.0f;

    for (std::size_t index = 0; index < kObservations.size(); ++index) {
        const auto& observation = kObservations[index];
        if (index != 0) {
            control_at += std::chrono::nanoseconds(
                static_cast<long long>(observation.controller_dt_ms *
                                       1000000.0f));
        }
        const auto captured_at = control_at - std::chrono::nanoseconds(
            static_cast<long long>(observation.observation_age_ms *
                                   1000000.0f));
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1), captured_at);
        frame.control_at = control_at;
        frame.lock_active = true;
        frame.detections = {{observation.x1,
                             observation.y1,
                             observation.x2,
                             observation.y2,
                             0.9f,
                             0}};
        if (kAimFromHead[index]) {
            const float center_x =
                (observation.x1 + observation.x2) * 0.5f;
            const float head_width =
                (observation.x2 - observation.x1) * 0.5f;
            frame.detections.push_back(head_box(
                center_x, observation.y1 + 6.0f,
                head_width, 10.0f));
        }
        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS,
               "最新人工失败段必须逐帧经公开 Aim seam 成功回放");
        if (!result.has_target) continue;
        expect(result.target.matched_observation_valid &&
                   result.target.matched_observation_aim_from_head ==
                       kAimFromHead[index],
               "最新人工失败段必须逐帧复现 Runtime 的 body/head 关联语义");
        if (result.has_command) {
            expect(aim.record_backend_completed_command(
                       frame.sequence,
                       frame.control_at + std::chrono::microseconds(
                           static_cast<long long>(
                               observation.backend_completion_ms *
                               1000.0f)),
                       result.command.dx_counts,
                       result.command.dy_counts),
                   "最新人工失败段必须写回同序列的公开整数完成命令");
        }

        const float observation_x =
            (observation.x1 + observation.x2) * 0.5f;
        const float observation_y =
            (observation.y1 + observation.y2) * 0.5f;
        if (index > kMeasurementStart) {
            observation_x_differences.push_back(
                std::fabs(observation_x - previous_observation_x));
            base_x_differences.push_back(
                std::fabs(result.target.base_aim_x - previous_base_x));
            observation_y_differences.push_back(
                std::fabs(observation_y - previous_observation_y));
            base_y_differences.push_back(
                std::fabs(result.target.base_aim_y - previous_base_y));
        }
        previous_observation_x = observation_x;
        previous_observation_y = observation_y;
        previous_base_x = result.target.base_aim_x;
        previous_base_y = result.target.base_aim_y;
    }

    const auto percentile = [](std::vector<float> values, float quantile) {
        std::sort(values.begin(), values.end());
        const float position = quantile * (values.size() - 1);
        const std::size_t lower = static_cast<std::size_t>(
            std::floor(position));
        const std::size_t upper = static_cast<std::size_t>(
            std::ceil(position));
        const float fraction = position - static_cast<float>(lower);
        return values[lower] * (1.0f - fraction) +
            values[upper] * fraction;
    };
    const float observation_x_p95 =
        percentile(observation_x_differences, 0.95f);
    const float base_x_p95 = percentile(base_x_differences, 0.95f);
    const float observation_y_p95 =
        percentile(observation_y_differences, 0.95f);
    const float base_y_p95 = percentile(base_y_differences, 0.95f);
    expect(base_x_p95 <= observation_x_p95 &&
               base_y_p95 <= observation_y_p95,
           "人工已声明世界 X 静止的最新失败段不得因短暂 head 关联缺失"
           "放大 base 对 matched Observation 的跟随，并须保留 Y；"
           "Observation/base P95 X/Y=" +
               std::to_string(observation_x_p95) + "/" +
               std::to_string(base_x_p95) + "/" +
               std::to_string(observation_y_p95) + "/" +
               std::to_string(base_y_p95));
    std::cout << "最新静态公开回放 P95: Observation/base X="
              << observation_x_p95 << '/' << base_x_p95
              << "，Y=" << observation_y_p95 << '/' << base_y_p95 << '\n';
}

void test_latest_physical_replay_brakes_before_horizontal_crossing() {
    using aim_latest_physical_replay_fixture::kMeasurementStart;
    using aim_latest_physical_replay_fixture::kObservations;

    AimConfig config;
    config.high_confidence = 0.25f;
    config.low_confidence = 0.10f;
    config.min_confirmed_hits = 2;
    config.acquisition_range_percent = 90.0f;
    config.body_aim_height_ratio = 0.35f;
    config.body_aim_range_percent = 50.0f;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.400f;
    config.max_counts_per_frame = 14.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = false;
    Aim aim(config);

    auto control_at =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    int previous_nonzero_direction = 0;
    int previous_error_direction = 0;
    int command_direction_reversals = 0;
    int error_direction_reversals = 0;
    int absolute_x_commands = 0;
    int command_direction_violations = 0;
    std::vector<float> observation_x_differences;
    std::vector<float> base_x_differences;
    std::vector<float> observation_y_differences;
    std::vector<float> base_y_differences;
    float previous_observation_x = 0.0f;
    float previous_observation_y = 0.0f;
    float previous_base_x = 0.0f;
    float previous_base_y = 0.0f;

    for (std::size_t index = 0; index < kObservations.size(); ++index) {
        const auto& observation = kObservations[index];
        if (index != 0) {
            control_at += std::chrono::nanoseconds(
                static_cast<long long>(observation.controller_dt_ms *
                                       1000000.0f));
        }
        const auto captured_at = control_at - std::chrono::nanoseconds(
            static_cast<long long>(observation.observation_age_ms *
                                   1000000.0f));
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1), captured_at);
        frame.control_at = control_at;
        frame.lock_active = true;
        frame.detections = {{observation.x1,
                             observation.y1,
                             observation.x2,
                             observation.y2,
                             0.9f,
                             0}};
        if (observation.aim_from_head) {
            const float center_x =
                (observation.x1 + observation.x2) * 0.5f;
            const float head_width =
                (observation.x2 - observation.x1) * 0.5f;
            frame.detections.push_back(head_box(
                center_x, observation.y1 + 6.0f, head_width, 10.0f));
        }
        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS,
               "最新 Physical red 必须逐帧经公开 Aim seam 成功处理");
        if (!result.has_target) continue;
        expect_current_horizontal_base(result, "最新 Physical 公开回放");
        expect(result.target.matched_observation_valid &&
                   result.target.matched_observation_aim_from_head ==
                       observation.aim_from_head,
               "最新 Physical red 必须保留逐帧 body/head 关联语义");
        if (result.has_command) {
            expect(aim.record_backend_completed_command(
                       frame.sequence,
                       frame.control_at + std::chrono::microseconds(
                           static_cast<long long>(
                               observation.backend_completion_ms *
                               1000.0f)),
                       result.command.dx_counts,
                       result.command.dy_counts),
                   "最新 Physical red 必须写回同序列整数完成命令");
        }

        const float observation_x =
            (observation.x1 + observation.x2) * 0.5f;
        const float observation_y =
            (observation.y1 + observation.y2) * 0.5f;
        if (index > kMeasurementStart) {
            observation_x_differences.push_back(
                std::fabs(observation_x - previous_observation_x));
            base_x_differences.push_back(
                std::fabs(result.target.base_aim_x - previous_base_x));
            observation_y_differences.push_back(
                std::fabs(observation_y - previous_observation_y));
            base_y_differences.push_back(
                std::fabs(result.target.base_aim_y - previous_base_y));
            absolute_x_commands += std::abs(result.command.dx_counts);
            const float error_x = result.target.aim_x -
                frame.control_center_x;
            const int error_direction = error_x > 0.0f
                ? 1 : (error_x < 0.0f ? -1 : 0);
            if (error_direction != 0) {
                if (previous_error_direction != 0 &&
                    error_direction != previous_error_direction) {
                    ++error_direction_reversals;
                }
                previous_error_direction = error_direction;
            }
            if (result.has_command) {
                const float error_y = result.target.aim_y -
                    frame.control_center_y;
                const float command_magnitude = std::hypot(
                    static_cast<float>(result.command.dx_counts),
                    static_cast<float>(result.command.dy_counts));
                if (result.command.dx_counts * error_x +
                            result.command.dy_counts * error_y <= 0.0f ||
                    command_magnitude >
                        config.max_counts_per_frame + 0.001f) {
                    ++command_direction_violations;
                }
            }
            const int direction = result.command.dx_counts > 0
                ? 1 : (result.command.dx_counts < 0 ? -1 : 0);
            if (direction != 0) {
                if (previous_nonzero_direction != 0 &&
                    direction != previous_nonzero_direction) {
                    ++command_direction_reversals;
                }
                previous_nonzero_direction = direction;
            }
        }
        previous_observation_x = observation_x;
        previous_observation_y = observation_y;
        previous_base_x = result.target.base_aim_x;
        previous_base_y = result.target.base_aim_y;
    }

    const auto percentile = [](std::vector<float> values, float quantile) {
        std::sort(values.begin(), values.end());
        const float position = quantile * (values.size() - 1);
        const std::size_t lower = static_cast<std::size_t>(
            std::floor(position));
        const std::size_t upper = static_cast<std::size_t>(
            std::ceil(position));
        const float fraction = position - static_cast<float>(lower);
        return values[lower] * (1.0f - fraction) +
            values[upper] * fraction;
    };
    const float observation_x_p95 =
        percentile(observation_x_differences, 0.95f);
    const float base_x_p95 = percentile(base_x_differences, 0.95f);
    const float observation_y_p95 =
        percentile(observation_y_differences, 0.95f);
    const float base_y_p95 = percentile(base_y_differences, 0.95f);
    expect(base_y_p95 <= observation_y_p95 &&
               command_direction_violations == 0,
           "最新 Physical 回放必须保持当前 Track X 锚点、Y 不放大、二维"
           "方向和 14-count 安全合同，"
           "Observation/base P95 X/Y/方向违规=" +
               std::to_string(observation_x_p95) + "/" +
               std::to_string(base_x_p95) + "/" +
               std::to_string(observation_y_p95) + "/" +
               std::to_string(base_y_p95) + "/" +
               std::to_string(command_direction_violations));
    expect(command_direction_reversals <= error_direction_reversals,
           "旧闭环录制必须保持命令换边不超出当前可见误差换边；绝对命令"
           "仅作反事实诊断，不再作为隐藏 reference 的兼容预算，"
           "命令/误差反向/绝对量=" +
               std::to_string(command_direction_reversals) + "/" +
               std::to_string(error_direction_reversals) + "/" +
               std::to_string(absolute_x_commands));
    std::cout << "最新 Physical 公开回放: X命令/误差反向/绝对量="
              << command_direction_reversals << '/'
              << error_direction_reversals << '/' << absolute_x_commands
              << "，Observation/base P95 X=" << observation_x_p95 << '/'
              << base_x_p95 << "，Y=" << observation_y_p95 << '/'
              << base_y_p95 << '\n';
}

void test_actual_game_superjump_current_common_translation_brakes_x() {
    using aim_superjump_actual_game_replay_fixture::kMeasurementStart;
    using aim_superjump_actual_game_replay_fixture::kObservations;

    AimConfig config;
    config.high_confidence = 0.25f;
    config.low_confidence = 0.10f;
    config.min_confirmed_hits = 2;
    config.acquisition_range_percent = 90.0f;
    config.body_aim_height_ratio = 0.35f;
    config.body_aim_range_percent = 50.0f;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.400f;
    config.max_counts_per_frame = 14.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = false;
    Aim aim(config);
    // 同一公开观测的基础几何不应取决于本分支自身的控制请求历史。
    Aim geometry_only(config);

    auto control_at =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    std::vector<float> observation_x_errors;
    std::vector<float> track_x_errors;
    std::vector<float> base_x_errors;
    std::vector<float> observation_relative_track_x_differences;
    std::vector<float> base_relative_track_x_differences;
    std::vector<float> observation_y_differences;
    std::vector<float> base_y_differences;
    int opposite_observation_x_commands = 0;
    int absolute_x_commands = 0;
    int command_contract_violations = 0;
    int eligible_current_closing_frames = 0;
    int damped_current_closing_frames = 0;
    std::uint64_t y_trace_signature = 1469598103934665603ULL;
    float previous_observation_y = 0.0f;
    float previous_base_y = 0.0f;
    float previous_observation_relative_track_x = 0.0f;
    float previous_base_relative_track_x = 0.0f;

    for (std::size_t index = 0; index < kObservations.size(); ++index) {
        const auto& observation = kObservations[index];
        if (index != 0) {
            control_at += std::chrono::nanoseconds(
                static_cast<long long>(observation.controller_dt_ms *
                                       1000000.0f));
        }
        const auto captured_at = control_at - std::chrono::nanoseconds(
            static_cast<long long>(observation.observation_age_ms *
                                   1000000.0f));
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1), captured_at);
        frame.control_at = control_at;
        frame.lock_active = true;
        frame.detections = {{observation.x1,
                             observation.y1,
                             observation.x2,
                             observation.y2,
                             0.9f,
                             0}};
        if (observation.aim_from_head) {
            const float center_x =
                (observation.x1 + observation.x2) * 0.5f;
            const float head_width =
                (observation.x2 - observation.x1) * 0.5f;
            frame.detections.push_back(head_box(
                center_x, observation.y1 + 6.0f, head_width, 10.0f));
        }

        const AimResult result = aim.process(frame);
        const AimResult geometry_result = geometry_only.process(frame);
        expect(geometry_result.status == AimStatus::SUCCESS,
               "基础几何对照必须使用合法配置且逐帧处理成功");
        if (geometry_result.has_command) {
            expect(geometry_only.record_backend_completed_command(
                       frame.sequence, frame.control_at, 0, 0),
                   "基础几何对照只确认合法的backend零应用量");
        }
        expect(result.has_target == geometry_result.has_target &&
                   (!result.has_target ||
                    (std::isfinite(result.target.base_aim_y) &&
                     std::fabs(result.target.base_aim_y - geometry_result.target.base_aim_y) <= 0.001f &&
                     result.target.base_aim_y >= result.target.y1 &&
                     result.target.base_aim_y <= result.target.y2)),
               "同一观测的基础Y几何必须独立于控制输出历史并留在当前Track内");
        expect(result.status == AimStatus::SUCCESS,
               "SuperJump 实际游戏回放必须逐帧经公开 Aim seam 成功处理");
        if (!result.has_target) continue;
        expect_current_horizontal_base(result, "SuperJump 实际游戏回放");
        expect(result.target.matched_observation_valid &&
                   result.target.matched_observation_aim_from_head ==
                       observation.aim_from_head,
               "SuperJump 实际游戏回放必须保留逐帧 body/head 关联语义");
        if (result.has_command) {
            expect(aim.record_backend_completed_command(
                       frame.sequence,
                       frame.control_at + std::chrono::microseconds(
                           static_cast<long long>(
                               observation.backend_completion_ms *
                               1000.0f)),
                       result.command.dx_counts,
                       result.command.dy_counts),
                   "SuperJump 实际游戏回放必须写回同序列整数完成命令");
        }

        const float observation_x =
            (observation.x1 + observation.x2) * 0.5f;
        const float observation_y =
            (observation.y1 + observation.y2) * 0.5f;
        const float track_x =
            (result.target.x1 + result.target.x2) * 0.5f;
        if (index >= kMeasurementStart) {
            const float observation_error_x =
                observation_x - frame.control_center_x;
            const float track_error_x = track_x - frame.control_center_x;
            const float base_error_x =
                result.target.base_aim_x - frame.control_center_x;
            const float observation_relative_track_x =
                observation_x - track_x;
            const float base_relative_track_x =
                result.target.base_aim_x - track_x;
            observation_x_errors.push_back(std::fabs(observation_error_x));
            track_x_errors.push_back(std::fabs(track_error_x));
            base_x_errors.push_back(std::fabs(base_error_x));
            if (std::fabs(observation_error_x) > config.deadzone_pixels &&
                result.command.dx_counts * observation_error_x < 0.0f) {
                ++opposite_observation_x_commands;
            }
            absolute_x_commands += std::abs(result.command.dx_counts);
            if (result.has_command) {
                const float command_error_x =
                    result.target.aim_x - frame.control_center_x;
                const float command_error_y =
                    result.target.aim_y - frame.control_center_y;
                const float command_magnitude = std::hypot(
                    static_cast<float>(result.command.dx_counts),
                    static_cast<float>(result.command.dy_counts));
                if (result.command.dx_counts * command_error_x +
                            result.command.dy_counts * command_error_y <= 0.0f ||
                    command_magnitude >
                        config.max_counts_per_frame + 0.001f) {
                    ++command_contract_violations;
                }
            }
            const float raw_common_x =
                result.control.reverse_translation_raw_common_x_roi_pixels;
            const float same_direction_filtered_x =
                base_error_x * result.control.filtered_x_counts;
            if (base_error_x * raw_common_x < 0.0f &&
                same_direction_filtered_x > 0.0f) {
                ++eligible_current_closing_frames;
                const float error_direction =
                    base_error_x > 0.0f ? 1.0f : -1.0f;
                const float before_d = result.control.filtered_x_counts +
                    result.control.modelled_response_x_counts;
                const float consumed_d = error_direction *
                    (before_d - result.control.desired_x_counts);
                expect(std::isfinite(before_d) && std::isfinite(consumed_d) &&
                           consumed_d >= -0.0001f &&
                           consumed_d <= std::max(0.0f, error_direction * before_d) + 0.0001f,
                       "当前闭合阻尼必须消费实际 PI+M 请求，不能增加同向请求或越过零");
                if (consumed_d > 0.0001f) {
                    ++damped_current_closing_frames;
                }
            }
            if (index > kMeasurementStart) {
                observation_relative_track_x_differences.push_back(std::fabs(
                    observation_relative_track_x -
                    previous_observation_relative_track_x));
                base_relative_track_x_differences.push_back(std::fabs(
                    base_relative_track_x - previous_base_relative_track_x));
                observation_y_differences.push_back(
                    std::fabs(observation_y - previous_observation_y));
                base_y_differences.push_back(
                    std::fabs(result.target.base_aim_y - previous_base_y));
            }
            const auto base_y_millipixel = static_cast<std::int64_t>(
                std::llround(result.target.base_aim_y * 1000.0f));
            y_trace_signature ^= static_cast<std::uint64_t>(
                base_y_millipixel + 1000000LL);
            y_trace_signature *= 1099511628211ULL;
            y_trace_signature ^= static_cast<std::uint64_t>(
                result.command.dy_counts + 128);
            y_trace_signature *= 1099511628211ULL;
            previous_observation_relative_track_x =
                observation_relative_track_x;
            previous_base_relative_track_x = base_relative_track_x;
        }
        previous_observation_y = observation_y;
        previous_base_y = result.target.base_aim_y;
    }

    const auto percentile = [](std::vector<float> values, float quantile) {
        std::sort(values.begin(), values.end());
        const float position = quantile * (values.size() - 1);
        const std::size_t lower = static_cast<std::size_t>(
            std::floor(position));
        const std::size_t upper = static_cast<std::size_t>(
            std::ceil(position));
        const float fraction = position - static_cast<float>(lower);
        return values[lower] * (1.0f - fraction) +
            values[upper] * fraction;
    };
    const float observation_x_p95 =
        percentile(observation_x_errors, 0.95f);
    const float track_x_p95 = percentile(track_x_errors, 0.95f);
    const float base_x_p95 = percentile(base_x_errors, 0.95f);
    const float observation_relative_track_x_d1_p95 =
        percentile(observation_relative_track_x_differences, 0.95f);
    const float base_relative_track_x_d1_p95 =
        percentile(base_relative_track_x_differences, 0.95f);
    const float observation_y_d1_p95 =
        percentile(observation_y_differences, 0.95f);
    const float base_y_d1_p95 =
        percentile(base_y_differences, 0.95f);

    std::cout << "[历史Y混合签名] test_actual_game_superjump_current_common_translation_brakes_x actual=" << y_trace_signature << " historical=" << 980425601653164214ULL << '\n';

    expect(base_y_d1_p95 <= observation_y_d1_p95 &&
               command_contract_violations == 0,
           "SuperJump 实际游戏回放必须逐帧冻结已人工通过的 Y 输出，"
           "并保留 Y 基础几何、二维命令方向与 14-count 安全域；"
           "Observation/base D1 P95/轨迹签名=" +
               std::to_string(observation_y_d1_p95) + "/" +
               std::to_string(base_y_d1_p95) + "/" +
               std::to_string(y_trace_signature));
    expect(eligible_current_closing_frames > 0 &&
               damped_current_closing_frames > 0 &&
               damped_current_closing_frames <= eligible_current_closing_frames,
           "当前 Track base 的 closing 路径必须实际消费同帧共同平移；"
           "旧 OLS reference 下的固定覆盖率不再是当前 feature 合同，"
           "eligible/damped=" +
               std::to_string(eligible_current_closing_frames) + "/" +
               std::to_string(damped_current_closing_frames));
    expect(std::fabs(observation_relative_track_x_d1_p95 - 0.328174f) <=
               0.0001f,
           "base X 单变量实验不得通过放大 Observation/Track 残差伪造 "
           "green；冻结 D1 P95=" +
               std::to_string(observation_relative_track_x_d1_p95));
    expect(opposite_observation_x_commands <= 29 &&
               command_contract_violations == 0,
           "实际窗口命令不得背离 Observation，且必须保持 14-count 安全域；"
           "旧闭环绝对命令总量只作反事实诊断，绝对量/反向量=" +
               std::to_string(absolute_x_commands) + "/" +
               std::to_string(opposite_observation_x_commands));
    expect(base_relative_track_x_d1_p95 <= 0.001f,
           "两个实际游戏 Run 均确认旧 base 自行摆动；新公开 base 必须逐帧"
           "等于当前 Track 锚点，不再新增任何框内 X 相位，"
           "Observation-Track/base-Track D1 P95=" +
               std::to_string(observation_relative_track_x_d1_p95) + "/" +
               std::to_string(base_relative_track_x_d1_p95));
    std::cout << "SuperJump 实际游戏公开回放: Observation/Track/base X abs P95="
              << observation_x_p95 << '/' << track_x_p95 << '/'
              << base_x_p95 << "，反向X命令="
              << opposite_observation_x_commands << "，X绝对命令量="
              << absolute_x_commands << "，当前closing减阻="
              << damped_current_closing_frames << '/'
              << eligible_current_closing_frames << "，Y D1 P95="
              << observation_y_d1_p95 << '/' << base_y_d1_p95
              << "，框内 X D1 P95="
              << observation_relative_track_x_d1_p95 << '/'
              << base_relative_track_x_d1_p95
              << "，Y签名=" << y_trace_signature << '\n';
}

void test_random_move_superjump_uses_available_x_integral_headroom() {
    using aim_superjump_random_move_replay_fixture::kMeasurementStart;
    using aim_superjump_random_move_replay_fixture::kObservations;

    AimConfig config;
    config.high_confidence = 0.25f;
    config.low_confidence = 0.10f;
    config.min_confirmed_hits = 2;
    config.acquisition_range_percent = 90.0f;
    config.body_aim_height_ratio = 0.35f;
    config.body_aim_range_percent = 50.0f;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.400f;
    config.max_counts_per_frame = 14.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = false;
    Aim aim(config);
    // 同一公开观测的基础几何不应取决于本分支自身的控制请求历史。
    Aim geometry_only(config);

    auto control_at =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    int crosshair_x_outside_target_box_frames = 0;
    int legacy_x_integral_cap_frames = 0;
    int x_integral_physical_headroom_frames = 0;
    int opposite_observation_x_commands = 0;
    int command_contract_violations = 0;
    int backend_completion_tapered_x_frames = 0;
    float maximum_absolute_x_integral = 0.0f;
    float maximum_command_magnitude = 0.0f;
    std::uint64_t y_trace_signature = 1469598103934665603ULL;
    float active_same_direction_zero_request = 0.0f;
    float active_same_direction_zero_direction = 0.0f;
    float maximum_same_direction_zero_request = 0.0f;
    int accumulated_subcount_zero_runs = 0;
    bool active_zero_run_exceeded_nearest_integer_boundary = false;
    std::string active_subcount_zero_trace;
    std::string maximum_subcount_zero_trace;

    for (std::size_t index = 0; index < kObservations.size(); ++index) {
        const auto& observation = kObservations[index];
        if (index != 0) {
            control_at += std::chrono::nanoseconds(
                static_cast<long long>(observation.controller_dt_ms *
                                       1000000.0f));
        }
        const auto captured_at = control_at - std::chrono::nanoseconds(
            static_cast<long long>(observation.observation_age_ms *
                                   1000000.0f));
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1), captured_at);
        frame.control_at = control_at;
        frame.lock_active = true;
        frame.detections = {{observation.x1,
                             observation.y1,
                             observation.x2,
                             observation.y2,
                             0.9f,
                             0}};
        if (observation.aim_from_head) {
            const float center_x =
                (observation.x1 + observation.x2) * 0.5f;
            const float head_width =
                (observation.x2 - observation.x1) * 0.5f;
            frame.detections.push_back(head_box(
                center_x, observation.y1 + 6.0f, head_width, 10.0f));
        }

        const AimResult result = aim.process(frame);
        const AimResult geometry_result = geometry_only.process(frame);
        expect(geometry_result.status == AimStatus::SUCCESS,
               "基础几何对照必须使用合法配置且逐帧处理成功");
        if (geometry_result.has_command) {
            expect(geometry_only.record_backend_completed_command(
                       frame.sequence, frame.control_at, 0, 0),
                   "基础几何对照只确认合法的backend零应用量");
        }
        expect(result.has_target == geometry_result.has_target &&
                   (!result.has_target ||
                    (std::isfinite(result.target.base_aim_y) &&
                     std::fabs(result.target.base_aim_y - geometry_result.target.base_aim_y) <= 0.001f &&
                     result.target.base_aim_y >= result.target.y1 &&
                     result.target.base_aim_y <= result.target.y2)),
               "同一观测的基础Y几何必须独立于控制输出历史并留在当前Track内");
        expect(result.status == AimStatus::SUCCESS,
               "RandomMove 实际游戏回放必须逐帧经公开 Aim seam 成功处理");
        if (!result.has_target) continue;
        expect_current_horizontal_base(result, "RandomMove 实际游戏回放");
        if (result.has_command) {
            expect(aim.record_backend_completed_command(
                       frame.sequence,
                       frame.control_at + std::chrono::microseconds(
                           static_cast<long long>(
                               observation.backend_completion_ms *
                               1000.0f)),
                       result.command.dx_counts,
                       result.command.dy_counts),
                   "RandomMove 实际游戏回放必须写回同序列整数完成命令");
        }
        if (index < kMeasurementStart) continue;

        if (result.control.closing_response_tapered_x) {
            ++backend_completion_tapered_x_frames;
        }

        const float observation_x =
            (observation.x1 + observation.x2) * 0.5f;
        const float observation_error_x =
            observation_x - frame.control_center_x;
        const float control_error_x =
            (result.target.aim_x - frame.control_center_x) *
            frame.source_pixels_per_roi_pixel_x;
        const float shaped_x = result.control.shaped_x_counts;
        const float shaped_direction_x = shaped_x > 0.0f
            ? 1.0f : (shaped_x < 0.0f ? -1.0f : 0.0f);
        const float hold_band = std::max(
            2.0f, config.deadzone_pixels * 1.5f);
        const bool one_x_count_fits_integer_vector = std::hypot(
            1.0f, static_cast<float>(result.command.dy_counts)) <=
            config.max_counts_per_frame;
        const bool same_direction_subcount_zero =
            result.control.quantization_zero_x &&
            std::fabs(control_error_x) > hold_band &&
            shaped_x * control_error_x > 0.0f &&
            std::fabs(shaped_x) < 0.5f &&
            one_x_count_fits_integer_vector;
        if (same_direction_subcount_zero) {
            if (active_same_direction_zero_direction !=
                    shaped_direction_x) {
                active_same_direction_zero_direction = shaped_direction_x;
                active_same_direction_zero_request = shaped_direction_x *
                    result.control.residual_before_quantization_x_counts;
                active_zero_run_exceeded_nearest_integer_boundary = false;
                active_subcount_zero_trace.clear();
            }
            active_same_direction_zero_request += std::fabs(shaped_x);
            active_subcount_zero_trace += " [" + std::to_string(index) +
                ":" + std::to_string(shaped_x) + "," +
                std::to_string(
                    result.control.residual_before_quantization_x_counts) +
                "," + std::to_string(result.command.dx_counts) + "," +
                std::to_string(result.command.dy_counts) + "]";
            if (active_same_direction_zero_request >
                maximum_same_direction_zero_request) {
                maximum_same_direction_zero_request =
                    active_same_direction_zero_request;
                maximum_subcount_zero_trace = active_subcount_zero_trace;
            }
            if (!active_zero_run_exceeded_nearest_integer_boundary &&
                active_same_direction_zero_request >= 0.5f) {
                ++accumulated_subcount_zero_runs;
                active_zero_run_exceeded_nearest_integer_boundary = true;
            }
        } else {
            active_same_direction_zero_request = 0.0f;
            active_same_direction_zero_direction = 0.0f;
            active_zero_run_exceeded_nearest_integer_boundary = false;
            active_subcount_zero_trace.clear();
        }
        const bool crosshair_x_outside_target_box =
            frame.control_center_x < result.target.x1 ||
            frame.control_center_x > result.target.x2;
        if (crosshair_x_outside_target_box) {
            ++crosshair_x_outside_target_box_frames;
            const float absolute_x_integral =
                std::fabs(result.control.feedforward_x_counts);
            maximum_absolute_x_integral = std::max(
                maximum_absolute_x_integral, absolute_x_integral);
            if (std::fabs(absolute_x_integral - 4.0f) <= 0.001f) {
                ++legacy_x_integral_cap_frames;
            }
            if (absolute_x_integral > 4.001f) {
                ++x_integral_physical_headroom_frames;
            }
        }
        if (result.has_command &&
            std::fabs(observation_error_x) > config.deadzone_pixels &&
            result.command.dx_counts * observation_error_x < 0.0f) {
            ++opposite_observation_x_commands;
        }
        if (result.has_command) {
            const float command_error_x =
                result.target.aim_x - frame.control_center_x;
            const float command_error_y =
                result.target.aim_y - frame.control_center_y;
            const float command_magnitude = std::hypot(
                static_cast<float>(result.command.dx_counts),
                static_cast<float>(result.command.dy_counts));
            maximum_command_magnitude = std::max(
                maximum_command_magnitude, command_magnitude);
            if (result.command.dx_counts * command_error_x +
                        result.command.dy_counts * command_error_y <= 0.0f ||
                command_magnitude > config.max_counts_per_frame + 0.001f) {
                ++command_contract_violations;
            }
        }
        const auto base_y_millipixel = static_cast<std::int64_t>(
            std::llround(result.target.base_aim_y * 1000.0f));
        y_trace_signature ^= static_cast<std::uint64_t>(
            base_y_millipixel + 1000000LL);
        y_trace_signature *= 1099511628211ULL;
        y_trace_signature ^= static_cast<std::uint64_t>(
            result.command.dy_counts + 128);
        y_trace_signature *= 1099511628211ULL;
    }

    std::cout << "[历史Y混合签名] test_random_move_superjump_uses_available_x_integral_headroom actual=" << y_trace_signature << " historical=" << 11072029325967839443ULL << '\n';

    expect(crosshair_x_outside_target_box_frames > 0,
           "RandomMove fixture 必须覆盖人工报告的 X 落后出框；"
           "越框/旧 4-count 上限帧=" +
               std::to_string(crosshair_x_outside_target_box_frames) + "/" +
               std::to_string(legacy_x_integral_cap_frames));
    expect(backend_completion_tapered_x_frames == 0,
           "RandomMove 实际回放不得把 backend completion 当作已观察物理"
           "效果额外制动 X，taper 帧=" +
               std::to_string(backend_completion_tapered_x_frames));
    expect(accumulated_subcount_zero_runs == 0 &&
               maximum_same_direction_zero_request < 0.5f,
           "RandomMove 实际回放中，同向且保持带外的亚计数 X 请求必须跨帧"
           "守恒；扣除上一枚脉冲的舍入债务后，连续零命令净累计不得越过"
           "最近整数边界，越界段/最大净累计=" +
               std::to_string(accumulated_subcount_zero_runs) + "/" +
               std::to_string(maximum_same_direction_zero_request) +
               "，轨迹=" + maximum_subcount_zero_trace);
    expect(x_integral_physical_headroom_frames > 0 &&
               opposite_observation_x_commands == 0 &&
               command_contract_violations == 0,
           "RandomMove 越框追赶必须允许 X 泄漏积分使用 4-count 以上、"
           "14-count 以内的既有物理余量，同时保持命令方向与二维安全域；"
           "headroom/反向/违规/max积分/max命令/Y签名=" +
               std::to_string(x_integral_physical_headroom_frames) + "/" +
               std::to_string(opposite_observation_x_commands) + "/" +
               std::to_string(command_contract_violations) + "/" +
               std::to_string(maximum_absolute_x_integral) + "/" +
               std::to_string(maximum_command_magnitude) + "/" +
               std::to_string(y_trace_signature));
    std::cout << "RandomMove 实际游戏公开回放: 越框/旧4-count/headroom="
              << crosshair_x_outside_target_box_frames << "/"
              << legacy_x_integral_cap_frames << "/"
              << x_integral_physical_headroom_frames
              << "，反向/二维违规=" << opposite_observation_x_commands
              << "/" << command_contract_violations
              << "，completion taper="
              << backend_completion_tapered_x_frames
              << "，亚计数零命令越界段/最大累计="
              << accumulated_subcount_zero_runs << "/"
              << maximum_same_direction_zero_request
              << "，max积分/max命令=" << maximum_absolute_x_integral
              << "/" << maximum_command_magnitude
              << "，Y签名=" << y_trace_signature << '\n';
}

void test_latest_random_move_tracking_x_uses_continuous_opening_evidence() {
    using aim_superjump_latest_random_move_replay_fixture::kMeasurementStart;
    using aim_superjump_latest_random_move_replay_fixture::kObservations;

    AimConfig config;
    config.high_confidence = 0.25f;
    config.low_confidence = 0.10f;
    config.min_confirmed_hits = 2;
    config.acquisition_range_percent = 90.0f;
    config.body_aim_height_ratio = 0.35f;
    config.body_aim_range_percent = 50.0f;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.400f;
    config.max_counts_per_frame = 14.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = false;
    Aim aim(config);
    // 同一公开观测的基础几何不应取决于本分支自身的控制请求历史。
    Aim geometry_only(config);

    auto control_at =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    int moderate_error_frames = 0;
    int opening_evidence_frames = 0;
    int opening_zero_command_frames = 0;
    int opening_absolute_x_counts = 0;
    int opening_curve_mismatch_frames = 0;
    int mismatch_zero_command_frames = 0;
    int moderate_zero_command_frames = 0;
    int moderate_absolute_x_counts = 0;
    int opposite_x_commands = 0;
    int command_contract_violations = 0;
    double underweighted_controller_ms = 0.0;
    std::uint64_t y_trace_signature = 1469598103934665603ULL;

    for (std::size_t index = 0; index < kObservations.size(); ++index) {
        const auto& observation = kObservations[index];
        if (index != 0) {
            control_at += std::chrono::nanoseconds(
                static_cast<long long>(observation.controller_dt_ms *
                                       1000000.0f));
        }
        const auto captured_at = control_at - std::chrono::nanoseconds(
            static_cast<long long>(observation.observation_age_ms *
                                   1000000.0f));
        AimFrame frame = make_frame(observation.source_sequence, captured_at);
        frame.control_at = control_at;
        frame.lock_active = true;
        frame.detections = {{observation.x1,
                             observation.y1,
                             observation.x2,
                             observation.y2,
                             0.9f,
                             0}};
        if (observation.aim_from_head) {
            const float center_x =
                (observation.x1 + observation.x2) * 0.5f;
            const float head_width =
                (observation.x2 - observation.x1) * 0.5f;
            frame.detections.push_back(head_box(
                center_x, observation.y1 + 6.0f, head_width, 10.0f));
        }

        const AimResult result = aim.process(frame);
        const AimResult geometry_result = geometry_only.process(frame);
        expect(geometry_result.status == AimStatus::SUCCESS,
               "基础几何对照必须使用合法配置且逐帧处理成功");
        if (geometry_result.has_command) {
            expect(geometry_only.record_backend_completed_command(
                       frame.sequence, frame.control_at, 0, 0),
                   "基础几何对照只确认合法的backend零应用量");
        }
        expect(result.has_target == geometry_result.has_target &&
                   (!result.has_target ||
                    (std::isfinite(result.target.base_aim_y) &&
                     std::fabs(result.target.base_aim_y - geometry_result.target.base_aim_y) <= 0.001f &&
                     result.target.base_aim_y >= result.target.y1 &&
                     result.target.base_aim_y <= result.target.y2)),
               "同一观测的基础Y几何必须独立于控制输出历史并留在当前Track内");
        expect(result.status == AimStatus::SUCCESS,
               "最新 RandomMove 实际回放必须逐帧经公开 Aim seam 成功处理");
        if (!result.has_target) continue;
        expect_current_horizontal_base(result, "最新 RandomMove 实际回放");
        if (result.has_command) {
            expect(aim.record_backend_completed_command(
                       frame.sequence,
                       frame.control_at + std::chrono::microseconds(
                           static_cast<long long>(
                               observation.backend_completion_ms * 1000.0f)),
                       result.command.dx_counts,
                       result.command.dy_counts),
                   "最新 RandomMove 实际回放必须写回同序列整数完成命令");
        }
        if (index < kMeasurementStart) continue;

        const float error_x =
            (result.target.aim_x - frame.control_center_x) *
            frame.source_pixels_per_roi_pixel_x;
        const float absolute_error_x = std::fabs(error_x);
        const float hold_band = std::max(
            2.0f, config.deadzone_pixels * 1.5f);
        if (absolute_error_x > hold_band && absolute_error_x <= 6.0f) {
            ++moderate_error_frames;
            moderate_absolute_x_counts += std::abs(result.command.dx_counts);
            if (result.command.dx_counts == 0) {
                ++moderate_zero_command_frames;
            }
            const float active_x_error_scale =
                1.0f - config.deadzone_pixels / absolute_error_x;
            const float common_motion_x =
                result.control.reverse_translation_raw_common_x_roi_pixels;
            const float common_consistency = std::clamp(
                std::fabs(result.control.
                              reverse_translation_control_evidence_x),
                0.0f,
                1.0f);
            const float error_direction = error_x > 0.0f ? 1.0f : -1.0f;
            const float pending_alignment_weight =
                result.control.pending_absolute_x_counts > 0.0f
                ? std::clamp(
                      0.5f *
                          (1.0f + error_direction *
                               result.control.pending_net_x_counts /
                               result.control.pending_absolute_x_counts),
                      0.0f,
                      1.0f)
                : 1.0f;
            const float opening_weight =
                error_x * common_motion_x > 0.0f
                ? common_consistency * common_consistency *
                      pending_alignment_weight
                : 0.0f;
            if (opening_weight > 0.0f) {
                ++opening_evidence_frames;
                opening_absolute_x_counts +=
                    std::abs(result.command.dx_counts);
                if (result.command.dx_counts == 0) {
                    ++opening_zero_command_frames;
                }
            }
            const float opening_regularized_scale =
                active_x_error_scale * active_x_error_scale *
                (active_x_error_scale +
                 opening_weight * (1.0f - active_x_error_scale));
            const float opening_deadzone_request = absolute_error_x *
                opening_regularized_scale * config.counts_per_pixel_x;
            if (std::fabs(
                    std::fabs(result.control.proportional_x_counts) -
                    opening_deadzone_request) > 0.0001f) {
                ++opening_curve_mismatch_frames;
                underweighted_controller_ms += observation.controller_dt_ms;
                if (result.command.dx_counts == 0) {
                    ++mismatch_zero_command_frames;
                }
            }
        }
        if (result.has_command &&
            result.command.dx_counts * error_x < 0.0f) {
            ++opposite_x_commands;
        }
        if (result.has_command) {
            const float command_error_y =
                result.target.aim_y - frame.control_center_y;
            const float magnitude = std::hypot(
                static_cast<float>(result.command.dx_counts),
                static_cast<float>(result.command.dy_counts));
            if (result.command.dx_counts * error_x +
                        result.command.dy_counts * command_error_y <= 0.0f ||
                magnitude > config.max_counts_per_frame + 0.001f) {
                ++command_contract_violations;
            }
        }
        const auto base_y_millipixel = static_cast<std::int64_t>(
            std::llround(result.target.base_aim_y * 1000.0f));
        y_trace_signature ^= static_cast<std::uint64_t>(
            base_y_millipixel + 1000000LL);
        y_trace_signature *= 1099511628211ULL;
        y_trace_signature ^= static_cast<std::uint64_t>(
            result.command.dy_counts + 128);
        y_trace_signature *= 1099511628211ULL;
    }

    std::cout << "[历史Y混合签名] test_latest_random_move_tracking_x_uses_continuous_opening_evidence actual=" << y_trace_signature << " historical=" << 37477423703017431ULL << '\n';

    expect(moderate_error_frames > 0 && opening_evidence_frames > 0 &&
               opening_curve_mismatch_frames == 0,
           "1309108 新 Run 中 2.25～6 px 的 X 追赶请求必须只随同向"
           "共同平移的一致性从 cubic 连续靠近 quadratic；反向库存、闭合、"
           "静止和形变相位仍保持 cubic。moderate/opening/mismatch/zero/ms=" +
               std::to_string(moderate_error_frames) + "/" +
               std::to_string(opening_evidence_frames) + "/" +
               std::to_string(opening_curve_mismatch_frames) + "/" +
               std::to_string(mismatch_zero_command_frames) + "/" +
               std::to_string(underweighted_controller_ms));
    expect(moderate_absolute_x_counts > 234 &&
               opening_absolute_x_counts > 94,
           "追赶相位增强必须让同一实际回放的中等误差与 opening 帧"
           "整数 X 总量高于 cubic 基线 234/94；单帧零命令由独立的"
           "累计量化守恒合同约束。moderate/opening/zero=" +
               std::to_string(moderate_absolute_x_counts) + "/" +
               std::to_string(opening_absolute_x_counts) + "/" +
               std::to_string(opening_zero_command_frames));
    expect(opposite_x_commands == 0 && command_contract_violations == 0,
           "X 追赶 red 自身必须保持当前方向、二维安全合同和已获人工稳定"
           "的 Y 逐帧签名，反向/违规/Y=" +
               std::to_string(opposite_x_commands) + "/" +
               std::to_string(command_contract_violations) + "/" +
               std::to_string(y_trace_signature));
    std::cout << "1309108 最新 RandomMove X 追赶: "
                 "moderate/opening/mismatch/zero/ms="
              << moderate_error_frames << "/" << opening_evidence_frames
              << "/" << opening_curve_mismatch_frames << "/"
              << mismatch_zero_command_frames << "/"
              << underweighted_controller_ms << "，moderate零帧/绝对X="
              << moderate_zero_command_frames << "/"
              << moderate_absolute_x_counts << "，反向/二维违规="
              << opposite_x_commands << "/" << command_contract_violations
              << "，opening零帧/绝对X=" << opening_zero_command_frames
              << "/" << opening_absolute_x_counts
              << "，Y签名=" << y_trace_signature << '\n';
}

void test_current_random_move_tracking_consumes_source_time_opening_phase() {
    using aim_superjump_current_random_move_replay_fixture::kMeasurementStart;
    using aim_superjump_current_random_move_replay_fixture::kObservations;

    AimConfig config;
    config.high_confidence = 0.25f;
    config.low_confidence = 0.10f;
    config.min_confirmed_hits = 2;
    config.acquisition_range_percent = 90.0f;
    config.body_aim_height_ratio = 0.35f;
    config.body_aim_range_percent = 50.0f;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.400f;
    config.max_counts_per_frame = 14.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = false;
    Aim aim(config);
    // 同一公开观测的基础几何不应取决于本分支自身的控制请求历史。
    Aim geometry_only(config);

    auto control_at =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    int opening_evidence_frames = 0;
    int residual_frames = 0;
    int unseen_frames = 0;
    int source_phase_request_frames = 0;
    int source_phase_consumption_frames = 0;
    int source_phase_consumption_mismatches = 0;
    int source_phase_direction_violations = 0;
    int source_phase_scope_violations = 0;
    int opposite_x_commands = 0;
    int command_contract_violations = 0;
    float absolute_source_phase_counts = 0.0f;
    std::uint64_t y_trace_signature = 1469598103934665603ULL;

    for (std::size_t index = 0; index < kObservations.size(); ++index) {
        const auto& observation = kObservations[index];
        if (index != 0) {
            control_at += std::chrono::nanoseconds(
                static_cast<long long>(observation.controller_dt_ms *
                                       1000000.0f));
        }
        const auto captured_at = control_at - std::chrono::nanoseconds(
            static_cast<long long>(observation.observation_age_ms *
                                   1000000.0f));
        AimFrame frame = make_frame(observation.source_sequence, captured_at);
        frame.control_at = control_at;
        frame.lock_active = true;
        frame.detections = {{observation.x1,
                             observation.y1,
                             observation.x2,
                             observation.y2,
                             0.9f,
                             0}};
        if (observation.aim_from_head) {
            const float center_x =
                (observation.x1 + observation.x2) * 0.5f;
            const float head_width =
                (observation.x2 - observation.x1) * 0.5f;
            frame.detections.push_back(head_box(
                center_x, observation.y1 + 6.0f, head_width, 10.0f));
        }

        const AimResult result = aim.process(frame);
        const AimResult geometry_result = geometry_only.process(frame);
        expect(geometry_result.status == AimStatus::SUCCESS,
               "基础几何对照必须使用合法配置且逐帧处理成功");
        if (geometry_result.has_command) {
            expect(geometry_only.record_backend_completed_command(
                       frame.sequence, frame.control_at, 0, 0),
                   "基础几何对照只确认合法的backend零应用量");
        }
        expect(result.has_target == geometry_result.has_target &&
                   (!result.has_target ||
                    (std::isfinite(result.target.base_aim_y) &&
                     std::fabs(result.target.base_aim_y - geometry_result.target.base_aim_y) <= 0.001f &&
                     result.target.base_aim_y >= result.target.y1 &&
                     result.target.base_aim_y <= result.target.y2)),
               "同一观测的基础Y几何必须独立于控制输出历史并留在当前Track内");
        expect(result.status == AimStatus::SUCCESS,
               "42949ce current RandomMove 回放必须逐帧成功处理");
        if (!result.has_target) continue;
        expect_current_horizontal_base(
            result, "42949ce current RandomMove source-time 回放");
        if (result.has_command) {
            expect(aim.record_backend_completed_command(
                       frame.sequence,
                       frame.control_at + std::chrono::microseconds(
                           static_cast<long long>(
                               observation.backend_completion_ms * 1000.0f)),
                       result.command.dx_counts,
                       result.command.dy_counts),
                   "42949ce current RandomMove 回放必须写回同序列完成命令");
        }
        if (index < kMeasurementStart) continue;

        const float error_x =
            (result.target.aim_x - frame.control_center_x) *
            frame.source_pixels_per_roi_pixel_x;
        const float error_y =
            (result.target.aim_y - frame.control_center_y) *
            frame.source_pixels_per_roi_pixel_y;
        const float common_motion_x =
            result.control.reverse_translation_raw_common_x_roi_pixels *
            frame.source_pixels_per_roi_pixel_x;
        const float common_consistency = std::clamp(
            std::fabs(
                result.control.reverse_translation_control_evidence_x),
            0.0f,
            1.0f);
        if (error_x * common_motion_x > 0.0f &&
            common_consistency > 0.0f) {
            ++opening_evidence_frames;
        }

        expect(result.control.residual_role_x &&
                   std::isfinite(result.control.execution_proportional_x_counts) &&
                   std::isfinite(result.control.execution_unseen_command_x_counts) &&
                   std::fabs(result.control.execution_proportional_x_counts +
                             result.control.feedforward_x_counts -
                             result.control.desired_before_reverse_x_counts) <= 0.0001f &&
                   result.control.observer_phase_command_x_counts == 0.0f,
               "实际执行P与残差必须完整解释整形前请求，不能冒报已废弃相位份额");
        ++residual_frames;
        if (std::fabs(result.control.execution_unseen_command_x_counts) > 0.0) ++unseen_frames;
        const float source_phase_request =
            result.control.observer_phase_command_x_counts;
        if (std::fabs(source_phase_request) > 0.0001f) {
            ++source_phase_request_frames;
            absolute_source_phase_counts +=
                std::fabs(source_phase_request);
            if (source_phase_request * error_x <= 0.0f) {
                ++source_phase_direction_violations;
            }
            if (error_x * common_motion_x <= 0.0f ||
                common_consistency <= 0.0f ||
                std::fabs(source_phase_request) >
                    std::fabs(result.control.proportional_x_counts) +
                        0.0001f) {
                ++source_phase_scope_violations;
            }
            const bool isolated_unconstrained_request =
                result.control.pending_absolute_x_counts < 0.0001f &&
                result.command.dy_counts == 0 &&
                std::fabs(
                    result.control.desired_before_reverse_x_counts) <
                    config.max_counts_per_frame - 1.0f;
            if (isolated_unconstrained_request) {
                ++source_phase_consumption_frames;
                const float reconstructed_request =
                    result.control.proportional_x_counts +
                    result.control.feedforward_x_counts +
                    source_phase_request;
                if (std::fabs(
                        result.control.desired_before_reverse_x_counts -
                        reconstructed_request) > 0.0001f) {
                    ++source_phase_consumption_mismatches;
                }
            }
        }
        if (result.has_command &&
            result.command.dx_counts * error_x < 0.0f) {
            ++opposite_x_commands;
        }
        if (result.has_command) {
            const float magnitude = std::hypot(
                static_cast<float>(result.command.dx_counts),
                static_cast<float>(result.command.dy_counts));
            if (result.command.dx_counts * error_x +
                        result.command.dy_counts * error_y <= 0.0f ||
                magnitude > config.max_counts_per_frame + 0.001f) {
                ++command_contract_violations;
            }
        }
        const auto base_y_millipixel = static_cast<std::int64_t>(
            std::llround(result.target.base_aim_y * 1000.0f));
        y_trace_signature ^= static_cast<std::uint64_t>(
            base_y_millipixel + 1000000LL);
        y_trace_signature *= 1099511628211ULL;
        y_trace_signature ^= static_cast<std::uint64_t>(
            result.command.dy_counts + 128);
        y_trace_signature *= 1099511628211ULL;
    }

    std::cout << "42949ce current RandomMove source-time phase: opening/phase/"
                 "abs counts="
              << opening_evidence_frames << "/"
              << source_phase_request_frames << "/"
              << absolute_source_phase_counts
              << "，消费/不匹配=" << source_phase_consumption_frames
              << "/" << source_phase_consumption_mismatches
              << "，phase反向/范围/X反向/二维违规="
              << source_phase_direction_violations << "/"
              << source_phase_scope_violations << "/"
              << opposite_x_commands << "/"
              << command_contract_violations << "，Y签名="
              << y_trace_signature << '\n';
    std::cout << "[历史Y混合签名] test_current_random_move_tracking_consumes_source_time_opening_phase actual=" << y_trace_signature << " historical=" << 11409656786570397192ULL << '\n';

    expect(opening_evidence_frames == 122 &&
               source_phase_request_frames == 0 &&
               absolute_source_phase_counts == 0.0f &&
               residual_frames > 0 && unseen_frames > 0,
           "current Run 已有 source-time opening 证据时，prediction-off "
           "tracking 必须覆盖非空执行库存并核对实际PI请求份额；opening/历史phase/counts=" +
               std::to_string(opening_evidence_frames) + "/" +
               std::to_string(source_phase_request_frames) + "/" +
               std::to_string(absolute_source_phase_counts));
    expect(source_phase_direction_violations == 0 &&
               source_phase_scope_violations == 0 &&
               source_phase_consumption_frames == 0 &&
               source_phase_consumption_mismatches == 0 &&
               opposite_x_commands == 0 &&
               command_contract_violations == 0,
           "source-time 相位请求不得自行反向，也不得改变逐帧方向与二维"
           "安全合同和 current Y 签名，消费/不匹配/phase反向/范围/"
           "X反向/违规/Y=" +
               std::to_string(source_phase_consumption_frames) + "/" +
               std::to_string(source_phase_consumption_mismatches) + "/" +
               std::to_string(source_phase_direction_violations) + "/" +
               std::to_string(source_phase_scope_violations) + "/" +
               std::to_string(opposite_x_commands) + "/" +
               std::to_string(command_contract_violations) + "/" +
               std::to_string(y_trace_signature));
}

void test_current_random_move_conserves_nonzero_x_quantization() {
    using aim_superjump_quantization_lag_replay_fixture::kMeasurementStart;
    using aim_superjump_quantization_lag_replay_fixture::kObservations;

    AimConfig config;
    config.high_confidence = 0.25f;
    config.low_confidence = 0.10f;
    config.min_confirmed_hits = 2;
    config.acquisition_range_percent = 90.0f;
    config.body_aim_height_ratio = 0.35f;
    config.body_aim_range_percent = 50.0f;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.400f;
    config.max_counts_per_frame = 14.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = false;
    Aim aim(config);
    // 同一公开观测的基础几何不应取决于本分支自身的控制请求历史。
    Aim geometry_only(config);

    auto control_at =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    int measurement_frames = 0;
    int opposite_error_x_frames = 0;
    int opposite_command_x_frames = 0;
    int saturated_request_frames = 0;
    int integer_cap_frames = 0;
    int nonsaturated_frames = 0;
    int command_contract_violations = 0;
    float continuous_x_counts = 0.0f;
    int integer_x_counts = 0;
    float cumulative_quantization_gap = 0.0f;
    float maximum_absolute_quantization_gap = 0.0f;
    bool quantization_gap_initialized = false;
    std::uint64_t y_trace_signature = 1469598103934665603ULL;

    for (std::size_t index = 0; index < kObservations.size(); ++index) {
        const auto& observation = kObservations[index];
        if (index != 0) {
            control_at += std::chrono::nanoseconds(
                static_cast<long long>(observation.controller_dt_ms *
                                       1000000.0f));
        }
        const auto captured_at = control_at - std::chrono::nanoseconds(
            static_cast<long long>(observation.observation_age_ms *
                                   1000000.0f));
        AimFrame frame = make_frame(observation.source_sequence, captured_at);
        frame.control_at = control_at;
        frame.lock_active = true;
        frame.detections = {{observation.x1,
                             observation.y1,
                             observation.x2,
                             observation.y2,
                             0.9f,
                             0}};
        if (observation.aim_from_head) {
            const float center_x =
                (observation.x1 + observation.x2) * 0.5f;
            const float head_width =
                (observation.x2 - observation.x1) * 0.5f;
            frame.detections.push_back(head_box(
                center_x, observation.y1 + 6.0f, head_width, 10.0f));
        }

        const AimResult result = aim.process(frame);
        const AimResult geometry_result = geometry_only.process(frame);
        expect(geometry_result.status == AimStatus::SUCCESS,
               "基础几何对照必须使用合法配置且逐帧处理成功");
        if (geometry_result.has_command) {
            expect(geometry_only.record_backend_completed_command(
                       frame.sequence, frame.control_at, 0, 0),
                   "基础几何对照只确认合法的backend零应用量");
        }
        expect(result.has_target == geometry_result.has_target &&
                   (!result.has_target ||
                    (std::isfinite(result.target.base_aim_y) &&
                     std::fabs(result.target.base_aim_y - geometry_result.target.base_aim_y) <= 0.001f &&
                     result.target.base_aim_y >= result.target.y1 &&
                     result.target.base_aim_y <= result.target.y2)),
               "同一观测的基础Y几何必须独立于控制输出历史并留在当前Track内");
        expect(result.status == AimStatus::SUCCESS,
               "e58255d RandomMove 量化回放必须逐帧成功处理");
        if (!result.has_target) continue;
        expect_current_horizontal_base(
            result, "e58255d RandomMove 量化回放");
        if (result.has_command) {
            expect(aim.record_backend_completed_command(
                       frame.sequence,
                       frame.control_at + std::chrono::microseconds(
                           static_cast<long long>(
                               observation.backend_completion_ms * 1000.0f)),
                       result.command.dx_counts,
                       result.command.dy_counts),
                   "e58255d RandomMove 量化回放必须写回同序列完成命令");
        }
        if (index < kMeasurementStart) continue;

        ++measurement_frames;
        const float error_x =
            (result.target.aim_x - frame.control_center_x) *
            frame.source_pixels_per_roi_pixel_x;
        const float error_y =
            (result.target.aim_y - frame.control_center_y) *
            frame.source_pixels_per_roi_pixel_y;
        if (error_x <= 0.0f ||
            result.control.shaped_x_counts <= 0.0f) {
            ++opposite_error_x_frames;
        }
        if (result.command.dx_counts * error_x < 0.0f) {
            ++opposite_command_x_frames;
        }
        if (std::fabs(result.control.desired_before_reverse_x_counts) >=
            config.max_counts_per_frame - 0.001f) {
            ++saturated_request_frames;
        }
        const float magnitude = std::hypot(
            static_cast<float>(result.command.dx_counts),
            static_cast<float>(result.command.dy_counts));
        if (result.has_command &&
            (result.command.dx_counts * error_x +
                     result.command.dy_counts * error_y <=
                 0.0f ||
             magnitude > config.max_counts_per_frame + 0.001f)) {
            ++command_contract_violations;
        }

        if (!quantization_gap_initialized) {
            cumulative_quantization_gap =
                result.control.residual_before_quantization_x_counts;
            quantization_gap_initialized = true;
        }
        continuous_x_counts += result.control.shaped_x_counts;
        integer_x_counts += result.command.dx_counts;
        const int pre_cap_x = static_cast<int>(std::lround(
            result.control.shaped_x_counts +
            result.control.residual_before_quantization_x_counts));
        const bool integer_cap = pre_cap_x != result.command.dx_counts &&
            std::hypot(static_cast<float>(pre_cap_x),
                       static_cast<float>(result.command.dy_counts)) >
                config.max_counts_per_frame;
        if (integer_cap) {
            ++integer_cap_frames;
            // 本夹具保留Y；X必须恰好占用其余二维预算，不允许额外丢数。
            const double remaining_x_squared =
                static_cast<double>(config.max_counts_per_frame) *
                    config.max_counts_per_frame -
                static_cast<double>(result.command.dy_counts) *
                    result.command.dy_counts;
            const int maximum_integer_x = static_cast<int>(std::floor(
                std::sqrt(std::max(0.0, remaining_x_squared))));
            expect(remaining_x_squared >= 0.0 &&
                       pre_cap_x > maximum_integer_x &&
                       result.command.dx_counts == maximum_integer_x,
                   "整数二维限幅必须保留剩余预算允许的最大同向X整数");
            cumulative_quantization_gap = 0.0f;
        } else {
            ++nonsaturated_frames;
            cumulative_quantization_gap +=
                result.control.shaped_x_counts -
                static_cast<float>(result.command.dx_counts);
            maximum_absolute_quantization_gap = std::max(
                maximum_absolute_quantization_gap,
                std::fabs(cumulative_quantization_gap));
        }

        const auto base_y_millipixel = static_cast<std::int64_t>(
            std::llround(result.target.base_aim_y * 1000.0f));
        y_trace_signature ^= static_cast<std::uint64_t>(
            base_y_millipixel + 1000000LL);
        y_trace_signature *= 1099511628211ULL;
        y_trace_signature ^= static_cast<std::uint64_t>(
            result.command.dy_counts + 128);
        y_trace_signature *= 1099511628211ULL;
    }

    std::cout << "e58255d sidecar 终段 X 量化守恒: 帧/浮点/整数/终差/最大差="
              << measurement_frames << "/" << continuous_x_counts << "/"
              << integer_x_counts << "/" << cumulative_quantization_gap
              << "/" << maximum_absolute_quantization_gap
              << "，非同向误差/反向命令/饱和/二维违规="
              << opposite_error_x_frames << "/"
              << opposite_command_x_frames << "/"
              << saturated_request_frames << "/"
              << command_contract_violations << "，Y签名="
              << y_trace_signature << '\n';
    std::cout << "[历史Y混合签名] test_current_random_move_conserves_nonzero_x_quantization actual=" << y_trace_signature << " historical=" << 10589705341803640821ULL << '\n';

    std::cout << "整数cap/未限幅段帧=" << integer_cap_frames << "/" << nonsaturated_frames << '\n';
    expect(integer_cap_frames > 0 && nonsaturated_frames > 0,
           "必须非空覆盖真实整数二维限幅和未限幅守恒段");
    expect(measurement_frames == 240 &&
               opposite_error_x_frames == 0 &&
               opposite_command_x_frames == 0 &&
               saturated_request_frames == 0 &&
               command_contract_violations == 0,
           "e58255d sidecar 终段必须先证明为持续同向、未饱和且满足二维"
           "安全合同的 X 追赶段，并冻结已获人工稳定的 Y 逐帧签名，"
           "帧/误差异号/命令反向/饱和/违规/Y=" +
               std::to_string(measurement_frames) + "/" +
               std::to_string(opposite_error_x_frames) + "/" +
               std::to_string(opposite_command_x_frames) + "/" +
               std::to_string(saturated_request_frames) + "/" +
               std::to_string(command_contract_violations) + "/" +
               std::to_string(y_trace_signature));
    expect(std::fabs(cumulative_quantization_gap) <= 0.5001f &&
               maximum_absolute_quantization_gap <= 0.5001f,
           "持续同向且未饱和的 X 浮点请求必须跨非零整数命令守恒；累计"
           "舍入差只能留在最近半个量化单位内，浮点/整数/终差/最大差=" +
               std::to_string(continuous_x_counts) + "/" +
               std::to_string(integer_x_counts) + "/" +
               std::to_string(cumulative_quantization_gap) + "/" +
               std::to_string(maximum_absolute_quantization_gap));
}

void test_actual_game_semantic_landmark_does_not_gain_base_x_phase() {
    using aim_superjump_landmark_replay_fixture::kMeasurementStart;
    using aim_superjump_landmark_replay_fixture::kObservations;

    AimConfig config;
    config.high_confidence = 0.25f;
    config.low_confidence = 0.10f;
    config.min_confirmed_hits = 2;
    config.acquisition_range_percent = 90.0f;
    config.body_aim_height_ratio = 0.35f;
    config.body_aim_range_percent = 50.0f;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.400f;
    config.max_counts_per_frame = 14.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = false;
    Aim aim(config);
    // 同一公开观测的基础几何不应取决于本分支自身的控制请求历史。
    Aim geometry_only(config);

    auto control_at =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    std::vector<float> landmark_relative_track_x_differences;
    std::vector<float> base_relative_track_x_differences;
    float previous_landmark_relative_track_x = 0.0f;
    float previous_base_relative_track_x = 0.0f;
    bool previous_landmark_valid = false;
    std::uint64_t y_trace_signature = 1469598103934665603ULL;
    int absolute_x_commands = 0;
    int opposite_landmark_x_commands = 0;
    int command_contract_violations = 0;
    int measured_valid_landmarks = 0;

    for (std::size_t index = 0; index < kObservations.size(); ++index) {
        const auto& observation = kObservations[index];
        if (index != 0) {
            control_at += std::chrono::nanoseconds(
                static_cast<long long>(observation.controller_dt_ms *
                                       1000000.0f));
        }
        const auto captured_at = control_at - std::chrono::nanoseconds(
            static_cast<long long>(observation.observation_age_ms *
                                   1000000.0f));
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1), captured_at);
        frame.control_at = control_at;
        frame.lock_active = true;
        frame.detections = {{observation.body_x1,
                             observation.body_y1,
                             observation.body_x2,
                             observation.body_y2,
                             0.9f,
                             0}};
        if (observation.head_valid) {
            frame.detections.push_back({observation.head_x1,
                                        observation.head_y1,
                                        observation.head_x2,
                                        observation.head_y2,
                                        0.95f,
                                        1});
        }

        const AimResult result = aim.process(frame);
        const AimResult geometry_result = geometry_only.process(frame);
        expect(geometry_result.status == AimStatus::SUCCESS,
               "基础几何对照必须使用合法配置且逐帧处理成功");
        if (geometry_result.has_command) {
            expect(geometry_only.record_backend_completed_command(
                       frame.sequence, frame.control_at, 0, 0),
                   "基础几何对照只确认合法的backend零应用量");
        }
        expect(result.has_target == geometry_result.has_target &&
                   (!result.has_target ||
                    (std::isfinite(result.target.base_aim_y) &&
                     std::fabs(result.target.base_aim_y - geometry_result.target.base_aim_y) <= 0.001f &&
                     result.target.base_aim_y >= result.target.y1 &&
                     result.target.base_aim_y <= result.target.y2)),
               "同一观测的基础Y几何必须独立于控制输出历史并留在当前Track内");
        expect(result.status == AimStatus::SUCCESS,
               "semantic landmark 实际像素回放必须逐帧经公开 Aim seam 成功");
        if (!result.has_target) continue;
        expect_current_horizontal_base(
            result, "semantic landmark 实际像素回放");
        expect(result.target.matched_observation_valid &&
                   result.target.matched_observation_aim_from_head ==
                       observation.head_valid,
               "semantic landmark 实际像素回放必须保留逐帧有效/遮挡语义");
        if (index < kMeasurementStart) continue;

        const float track_x =
            (result.target.x1 + result.target.x2) * 0.5f;
        const float base_relative_track_x =
            result.target.base_aim_x - track_x;
        if (observation.head_valid) {
            const float landmark_x =
                (observation.head_x1 + observation.head_x2) * 0.5f;
            const float landmark_relative_track_x = landmark_x - track_x;
            ++measured_valid_landmarks;
            if (previous_landmark_valid) {
                landmark_relative_track_x_differences.push_back(std::fabs(
                    landmark_relative_track_x -
                    previous_landmark_relative_track_x));
                base_relative_track_x_differences.push_back(std::fabs(
                    base_relative_track_x - previous_base_relative_track_x));
            }
            const float landmark_error_x =
                landmark_x - frame.control_center_x;
            if (std::fabs(landmark_error_x) > config.deadzone_pixels &&
                result.command.dx_counts * landmark_error_x < 0.0f) {
                ++opposite_landmark_x_commands;
            }
            previous_landmark_relative_track_x =
                landmark_relative_track_x;
            previous_base_relative_track_x = base_relative_track_x;
            previous_landmark_valid = true;
        } else {
            previous_landmark_valid = false;
        }
        absolute_x_commands += std::abs(result.command.dx_counts);
        if (result.has_command) {
            const float command_error_x =
                result.target.aim_x - frame.control_center_x;
            const float command_error_y =
                result.target.aim_y - frame.control_center_y;
            const float command_magnitude = std::hypot(
                static_cast<float>(result.command.dx_counts),
                static_cast<float>(result.command.dy_counts));
            if (result.command.dx_counts * command_error_x +
                        result.command.dy_counts * command_error_y <= 0.0f ||
                command_magnitude > config.max_counts_per_frame + 0.001f) {
                ++command_contract_violations;
            }
        }
        const auto base_y_millipixel = static_cast<std::int64_t>(
            std::llround(result.target.base_aim_y * 1000.0f));
        y_trace_signature ^= static_cast<std::uint64_t>(
            base_y_millipixel + 1000000LL);
        y_trace_signature *= 1099511628211ULL;
        y_trace_signature ^= static_cast<std::uint64_t>(
            result.command.dy_counts + 128);
        y_trace_signature *= 1099511628211ULL;
    }

    const auto percentile = [](std::vector<float> values, float quantile) {
        std::sort(values.begin(), values.end());
        const float position = quantile * (values.size() - 1);
        const std::size_t lower = static_cast<std::size_t>(
            std::floor(position));
        const std::size_t upper = static_cast<std::size_t>(
            std::ceil(position));
        const float fraction = position - static_cast<float>(lower);
        return values[lower] * (1.0f - fraction) +
            values[upper] * fraction;
    };
    const float landmark_relative_track_x_d1_p95 = percentile(
        landmark_relative_track_x_differences, 0.95f);
    const float base_relative_track_x_d1_p95 = percentile(
        base_relative_track_x_differences, 0.95f);

    std::cout << "[历史Y混合签名] test_actual_game_semantic_landmark_does_not_gain_base_x_phase actual=" << y_trace_signature << " historical=" << 2837135020535285502ULL << '\n';

    expect(measured_valid_landmarks == 150 &&
               std::fabs(landmark_relative_track_x_d1_p95 - 0.361191f) <=
                   0.0001f,
           "semantic landmark 实际像素窗口必须保持足够 VALID coverage");
    expect(opposite_landmark_x_commands <= 19 &&
               command_contract_violations == 0,
           "diagnostic landmark 窗口必须逐帧冻结 Y 输出，并保持命令方向"
           "与 14-count 安全域；旧闭环 X 总量只作迁移诊断");
    expect(base_relative_track_x_d1_p95 <= 0.001f,
           "独立 semantic landmark 有效时，base 必须仍等于当前 Track "
           "锚点；landmark 继续 diagnostic-only，不得反向接入控制；"
           "landmark-Track/"
           "base-Track D1 P95=" +
               std::to_string(landmark_relative_track_x_d1_p95) + "/" +
               std::to_string(base_relative_track_x_d1_p95));
    std::cout << "semantic landmark 实际回放: VALID="
              << measured_valid_landmarks << "，框内 X D1 P95="
              << landmark_relative_track_x_d1_p95 << '/'
              << base_relative_track_x_d1_p95 << "，X绝对/反向命令="
              << absolute_x_commands << '/' << opposite_landmark_x_commands
              << "，Y签名=" << y_trace_signature << '\n';
}

void test_tracking_derivative_separates_in_box_reference_from_common_translation() {
    constexpr int kReferenceFrameCount = 104;
    constexpr int kReferenceBranchFrame = 100;
    constexpr int kReferencePreviousFrame = 102;
    constexpr int kReferenceCurrentFrame = 103;
    constexpr int kCommonFrameCount = 42;
    constexpr int kCommonPreviousFrame = 40;
    constexpr int kCommonCurrentFrame = 41;
    constexpr auto kFrameStep = std::chrono::microseconds(4167);
    constexpr float kNarrowBranchWidth = 16.0f;
    constexpr float kWideBranchWidth = 32.0f;
    constexpr float kNarrowCurrentWidth = 16.0f;
    // 两个值只用于让成对 public trace 在当前帧重新得到相同 base/Track；
    // 它们不是 production 框宽阈值，也不进入控制分支。
    constexpr float kWideCurrentWidth = 13.35f;
    constexpr float kCurrentError = 1.5f;

    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 2.25f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 14.0f;
    config.acquisition_range_percent = 150.0f;
    config.body_aim_range_percent = 50.0f;
    config.enable_prediction = false;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;

    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    const auto track_center_x = [](const AimResult& result) {
        return (result.target.x1 + result.target.x2) * 0.5f;
    };
    const auto reference_x = [&](const AimResult& result) {
        return result.target.base_aim_x - track_center_x(result);
    };
    const auto make_reference_frame = [&](int index,
                                           float branch_width,
                                           float current_width) {
        const int pose_sample = std::min(index, 99);
        const int phase_index = pose_sample % 34;
        const float pose_phase = phase_index <= 17
            ? -1.0f + static_cast<float>(phase_index) * (2.0f / 17.0f)
            : 1.0f - static_cast<float>(phase_index - 17) *
                (2.0f / 17.0f);
        const float true_x = 60.0f +
            static_cast<float>(std::min(index, 99)) * 0.80f;
        float width = 16.0f + pose_phase * 0.5f;
        if (index == kReferenceBranchFrame) width = branch_width;
        if (index == kReferenceCurrentFrame) width = current_width;
        const float height = 70.0f + pose_phase * 1.8f;
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + kFrameStep * index);
        frame.control_at = frame.captured_at +
            std::chrono::milliseconds(1);
        frame.control_center_y = 160.0f;
        frame.detections = {body_box(
            true_x + pose_phase * 3.0f,
            175.0f,
            width,
            height)};
        return frame;
    };

    struct GeometryTrace {
        std::array<float, kReferenceFrameCount> base_x{};
        std::array<float, kReferenceFrameCount> base_y{};
        int valid_frames = 0;
    };
    // 首次 pass 仍只调用 Aim::process()；它为第二次控制 pass 提供公开
    // base 几何，使 P/PI、smoothing 和库存能在 reference 分叉两侧等价。
    const auto trace_geometry = [&](float branch_width,
                                    float current_width) {
        Aim aim(config);
        GeometryTrace trace;
        for (int index = 0; index < kReferenceFrameCount; ++index) {
            AimFrame frame = make_reference_frame(
                index, branch_width, current_width);
            frame.lock_active = true;
            const AimResult result = aim.process(frame);
            if (result.status != AimStatus::SUCCESS || !result.has_target) {
                continue;
            }
            ++trace.valid_frames;
            trace.base_x[index] = result.target.base_aim_x;
            trace.base_y[index] = result.target.base_aim_y;
        }
        return trace;
    };

    const GeometryTrace narrow_geometry = trace_geometry(
        kNarrowBranchWidth, kNarrowCurrentWidth);
    const GeometryTrace wide_geometry = trace_geometry(
        kWideBranchWidth, kWideCurrentWidth);
    const float previous_control_center_x =
        narrow_geometry.base_x[kReferencePreviousFrame] - 1.48f;
    const float current_control_center_x =
        (narrow_geometry.base_x[kReferenceCurrentFrame] +
         wide_geometry.base_x[kReferenceCurrentFrame]) * 0.5f -
        kCurrentError;

    struct ReferenceSample {
        AimResult previous;
        AimResult current;
        float previous_control_center_x = 0.0f;
        float current_control_center_x = 0.0f;
        int valid_frames = 0;
        int completed_frames = 0;
    };
    const auto run_reference_case = [&](float branch_width,
                                        float current_width,
                                        const GeometryTrace& geometry) {
        Aim aim(config);
        ReferenceSample sample;
        for (int index = 0; index < kReferenceFrameCount; ++index) {
            AimFrame frame = make_reference_frame(
                index, branch_width, current_width);
            frame.lock_active = true;
            frame.control_center_y = geometry.base_y[index];
            if (index < kReferenceBranchFrame) {
                frame.control_center_x = geometry.base_x[index] - 6.0f;
            } else if (index < kReferencePreviousFrame) {
                frame.control_center_x = geometry.base_x[index] -
                    kCurrentError;
            } else if (index == kReferencePreviousFrame) {
                frame.control_center_x = previous_control_center_x;
                sample.previous_control_center_x = frame.control_center_x;
            } else {
                frame.control_center_x = current_control_center_x;
                sample.current_control_center_x = frame.control_center_x;
            }
            const AimResult result = aim.process(frame);
            if (result.status == AimStatus::SUCCESS && result.has_target &&
                result.control.evaluated) {
                ++sample.valid_frames;
            }
            if (index == kReferencePreviousFrame) sample.previous = result;
            if (index == kReferenceCurrentFrame) {
                sample.current = result;
                continue;
            }
            if (result.has_command && aim.record_backend_completed_command(
                    frame.sequence,
                    frame.control_at + std::chrono::microseconds(100),
                    result.command.dx_counts,
                    result.command.dy_counts)) {
                ++sample.completed_frames;
            }
        }
        return sample;
    };

    const ReferenceSample narrow_reference = run_reference_case(
        kNarrowBranchWidth, kNarrowCurrentWidth, narrow_geometry);
    const ReferenceSample faster_reference = run_reference_case(
        kWideBranchWidth, kWideCurrentWidth, wide_geometry);
    const float narrow_previous_error =
        narrow_reference.previous.target.base_aim_x -
        narrow_reference.previous_control_center_x;
    const float faster_previous_error =
        faster_reference.previous.target.base_aim_x -
        faster_reference.previous_control_center_x;
    const float narrow_current_error =
        narrow_reference.current.target.base_aim_x -
        narrow_reference.current_control_center_x;
    const float faster_current_error =
        faster_reference.current.target.base_aim_x -
        faster_reference.current_control_center_x;
    const float narrow_reference_delta =
        reference_x(narrow_reference.current) -
        reference_x(narrow_reference.previous);
    const float faster_reference_delta =
        reference_x(faster_reference.current) -
        reference_x(faster_reference.previous);
    const float narrow_track_delta =
        track_center_x(narrow_reference.current) -
        track_center_x(narrow_reference.previous);
    const float faster_track_delta =
        track_center_x(faster_reference.current) -
        track_center_x(faster_reference.previous);
    const float narrow_reference_damping =
        narrow_reference.current.control.filtered_x_counts +
        narrow_reference.current.control.modelled_response_x_counts -
        narrow_reference.current.control.desired_x_counts;
    const float faster_reference_damping =
        faster_reference.current.control.filtered_x_counts +
        faster_reference.current.control.modelled_response_x_counts -
        faster_reference.current.control.desired_x_counts;

    expect(narrow_geometry.valid_frames == kReferenceFrameCount &&
               wide_geometry.valid_frames == kReferenceFrameCount &&
               narrow_reference.valid_frames == kReferenceFrameCount &&
               faster_reference.valid_frames == kReferenceFrameCount &&
               narrow_reference.completed_frames ==
                   faster_reference.completed_frames &&
               narrow_reference.completed_frames > 0,
           "reference-only 成对夹具必须逐帧保留公开目标、控制求值和"
           "backend-completed 历史，geometry/control/completed=" +
               std::to_string(narrow_geometry.valid_frames) + "/" +
               std::to_string(wide_geometry.valid_frames) + "/" +
               std::to_string(narrow_reference.valid_frames) + "/" +
               std::to_string(faster_reference.valid_frames) + "/" +
               std::to_string(narrow_reference.completed_frames) + "/" +
               std::to_string(faster_reference.completed_frames));
    expect(std::fabs(narrow_track_delta - faster_track_delta) < 0.0001f &&
               std::fabs(track_center_x(narrow_reference.current) -
                         track_center_x(faster_reference.current)) < 0.0001f &&
               narrow_reference.current.target.matched_observation_valid &&
               faster_reference.current.target.matched_observation_valid &&
               !narrow_reference.current.target.
                   matched_observation_head_only &&
               !faster_reference.current.target.
                   matched_observation_head_only &&
               !narrow_reference.current.target.
                   matched_observation_aim_from_head &&
               !faster_reference.current.target.
                   matched_observation_aim_from_head &&
               std::fabs(
                   (narrow_reference.current.target.
                        matched_observation_x1 +
                    narrow_reference.current.target.
                        matched_observation_x2) * 0.5f -
                   (faster_reference.current.target.
                        matched_observation_x1 +
                    faster_reference.current.target.
                        matched_observation_x2) * 0.5f) < 0.0001f &&
               std::fabs(narrow_current_error - faster_current_error) <
                   0.001f &&
               std::fabs(narrow_current_error - kCurrentError) < 0.001f &&
               std::fabs(faster_previous_error - narrow_previous_error) <
                   0.001f &&
               std::fabs(narrow_reference_delta) < 0.0001f &&
               std::fabs(faster_reference_delta) < 0.0001f,
           "成对历史 reference 分叉必须保持相同 Track 公共平移、前后帧"
           "当前 base 和完整误差；历史端点不得再泄漏到公开 base，"
           "trackΔ/refΔ/prev/current=" +
               std::to_string(narrow_track_delta) + "/" +
               std::to_string(faster_track_delta) + "/" +
               std::to_string(narrow_reference_delta) + "/" +
               std::to_string(faster_reference_delta) + "/" +
               std::to_string(narrow_previous_error) + "/" +
               std::to_string(faster_previous_error) + "/" +
               std::to_string(narrow_current_error) + "/" +
               std::to_string(faster_current_error));
    expect(std::fabs(narrow_reference.current.control.proportional_x_counts) <
                    0.0001f &&
               std::fabs(faster_reference.current.control.
                             proportional_x_counts) < 0.0001f &&
               std::fabs(narrow_reference.current.control.
                             pending_net_x_counts -
                         faster_reference.current.control.
                             pending_net_x_counts) < 0.0001f &&
               std::fabs(narrow_reference.current.control.
                             pending_absolute_x_counts -
                         faster_reference.current.control.
                             pending_absolute_x_counts) < 0.0001f,
           "reference-only 分叉不得改变 sourceP 或 backend-completed "
           "库存，P/积分/滤波/net/absolute=" +
               std::to_string(narrow_reference.current.control.
                                  proportional_x_counts) + "/" +
               std::to_string(faster_reference.current.control.
                                  proportional_x_counts) + "/" +
               std::to_string(narrow_reference.current.control.
                                  feedforward_x_counts) + "/" +
               std::to_string(faster_reference.current.control.
                                  feedforward_x_counts) + "/" +
               std::to_string(narrow_reference.current.control.
                                  filtered_x_counts) + "/" +
               std::to_string(faster_reference.current.control.
                                  filtered_x_counts) + "/" +
               std::to_string(narrow_reference.current.control.
                                  pending_net_x_counts) + "/" +
               std::to_string(faster_reference.current.control.
                                  pending_net_x_counts) + "/" +
               std::to_string(narrow_reference.current.control.
                                  pending_absolute_x_counts) + "/" +
               std::to_string(faster_reference.current.control.
                                  pending_absolute_x_counts));
    // 两支相同中心而端点区间不同；M/R不是可直接相等的隔离变量。
    expect(std::fabs(narrow_reference.current.target.matched_observation_x1 -
                     faster_reference.current.target.matched_observation_x1) > 0.0001f,
           "reference夹具必须确实保留不同raw端点区间");
    for (const auto* result : {&narrow_reference.current, &faster_reference.current}) {
        expect(std::isfinite(result->control.execution_proportional_x_counts) &&
                   std::isfinite(result->control.error_derivative_x_source_pixels_per_second) &&
                   std::isfinite(result->control.shaped_x_counts) &&
                   std::hypot(static_cast<float>(result->command.dx_counts),
                              static_cast<float>(result->command.dy_counts)) <=
                       config.max_counts_per_frame + 0.001f &&
                   result->command.dx_counts * narrow_current_error >= 0.0f,
               "reference隔离必须保留有限值、最终方向和原二维cap");
    }
    expect(std::fabs(narrow_reference.current.control.execution_proportional_x_counts -
                     faster_reference.current.control.execution_proportional_x_counts) < 0.0001f &&
               narrow_reference.current.command.dx_counts == faster_reference.current.command.dx_counts &&
               narrow_reference.current.command.dx_counts != 0 &&
               narrow_reference.current.command.dy_counts == faster_reference.current.command.dy_counts,
           "不同raw区间/M历史仍须保留同执行P、非空最终整数与Y输出");
    expect(std::fabs(narrow_reference_damping -
                     faster_reference_damping) < 0.0001f &&
               std::fabs(narrow_reference.current.control.desired_x_counts -
                         faster_reference.current.control.desired_x_counts) <
                   0.0001f &&
               std::abs(faster_reference.current.command.dx_counts) <=
                   std::abs(narrow_reference.current.command.dx_counts) &&
               faster_reference.current.command.dy_counts ==
                   narrow_reference.current.command.dy_counts &&
               std::hypot(
                   static_cast<float>(
                       faster_reference.current.command.dx_counts),
                   static_cast<float>(
                       faster_reference.current.command.dy_counts)) <=
                   config.max_counts_per_frame,
           "Track 公共平移、当前完整误差及其他控制状态相同时，"
           "框内 reference 斜率不得改变 X 阻尼，damping/request=" +
               std::to_string(narrow_reference_damping) + "/" +
               std::to_string(faster_reference_damping) + "/" +
               std::to_string(narrow_reference.current.control.
                                  desired_x_counts) + "/" +
               std::to_string(faster_reference.current.control.
                                  desired_x_counts));

    struct CommonSample {
        AimResult previous;
        AimResult current;
        int valid_frames = 0;
        int completed_frames = 0;
        int requested_frames = 0;
        int unapplied_frames = 0;
        std::vector<std::array<std::int64_t, 4>> applied_history;
    };
    const auto run_common_case = [&](bool faster_closing,
                                     bool controlled_history) {
        Aim aim(config);
        CommonSample sample;
        for (int index = 0; index < kCommonFrameCount; ++index) {
            float center_x = 180.0f;
            if (faster_closing && index == kCommonPreviousFrame) {
                center_x = 181.041667f;
            } else if (faster_closing && index == kCommonCurrentFrame) {
                center_x = 179.6680f;
            }
            AimFrame frame = make_frame(
                static_cast<std::uint64_t>(index + 1),
                base + std::chrono::seconds(2) + kFrameStep * index);
            frame.control_at = frame.captured_at +
                std::chrono::milliseconds(1);
            frame.control_center_x = index < 20 ? 174.0f : 178.5f;
            frame.control_center_y = 160.0f;
            frame.lock_active = true;
            frame.detections = {body_box(center_x, 172.0f, 40.0f, 80.0f)};
            const AimResult result = aim.process(frame);
            if (result.status == AimStatus::SUCCESS && result.has_target &&
                result.control.evaluated) {
                ++sample.valid_frames;
            }
            if (index == kCommonPreviousFrame) sample.previous = result;
            if (index == kCommonCurrentFrame) {
                sample.current = result;
                continue;
            }
            if (result.has_command) ++sample.requested_frames;
            // 自然分支始终确认自身请求。隔离 closing 的受控分支只在
            // 分叉帧明确模拟未应用；不修改或覆盖该帧公开请求。
            const bool unapplied = controlled_history &&
                index == kCommonPreviousFrame;
            if (result.has_command || unapplied) {
                const auto completed_at = frame.control_at +
                    std::chrono::microseconds(100);
                const int applied_x = unapplied ? 0 : result.command.dx_counts;
                const int applied_y = unapplied ? 0 : result.command.dy_counts;
                const bool confirmed = aim.record_backend_completed_command(
                    frame.sequence, completed_at, applied_x, applied_y);
                expect(confirmed, "common 每条请求必须按本支执行政策成功确认");
                if (confirmed) {
                    ++sample.completed_frames;
                    sample.applied_history.push_back({
                        static_cast<std::int64_t>(frame.sequence),
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            completed_at - base).count(),
                        applied_x, applied_y});
                    if (unapplied) ++sample.unapplied_frames;
                }
            }
        }
        if (!controlled_history) {
            expect(sample.unapplied_frames == 0 &&
                       sample.completed_frames == sample.requested_frames &&
                       sample.applied_history.size() ==
                           static_cast<std::size_t>(sample.requested_frames),
                   "common 自然分支不能漏确认、补零或丢弃自身请求");
        }
        return sample;
    };

    // 同历史是 closing 隔离比较的前提。独立运动追加可以使自然分支
    // 产生不同请求数，因此两种执行政策分别覆盖，不能拿受控结果
    // 代替自然行为。原几何、closing 数值、Y 和物理上限在两支均检查。
    for (const bool controlled_history : {false, true}) {
        const CommonSample stationary_common = run_common_case(false, controlled_history);
        const CommonSample faster_common = run_common_case(true, controlled_history);
        if (controlled_history) {
            expect(stationary_common.completed_frames == faster_common.completed_frames &&
                       stationary_common.completed_frames > 0 &&
                       stationary_common.unapplied_frames == 1 &&
                       faster_common.unapplied_frames == 1 &&
                       stationary_common.applied_history == faster_common.applied_history,
                   "common 受控分支必须逐条保持相同序号、时刻与实际应用 counts");
        }
        const float stationary_common_previous_error =
            stationary_common.previous.target.base_aim_x - 178.5f;
        const float faster_common_previous_error =
            faster_common.previous.target.base_aim_x - 178.5f;
        const float stationary_common_current_error =
            stationary_common.current.target.base_aim_x - 178.5f;
        const float faster_common_current_error =
            faster_common.current.target.base_aim_x - 178.5f;
        const float stationary_common_damping =
            stationary_common.current.control.filtered_x_counts -
            stationary_common.current.control.desired_x_counts;
        const float faster_common_damping =
            faster_common.current.control.filtered_x_counts -
            faster_common.current.control.desired_x_counts;

        expect(stationary_common.valid_frames == kCommonFrameCount &&
                   faster_common.valid_frames == kCommonFrameCount &&
                   stationary_common.completed_frames > 0 &&
                   std::fabs(reference_x(stationary_common.previous)) < 0.0001f &&
                   std::fabs(reference_x(faster_common.previous)) < 0.0001f &&
                   std::fabs(reference_x(stationary_common.current)) < 0.0001f &&
                   std::fabs(reference_x(faster_common.current)) < 0.0001f &&
                   std::fabs(track_center_x(stationary_common.current) -
                             track_center_x(faster_common.current)) < 0.001f &&
                   std::fabs(stationary_common_current_error -
                             faster_common_current_error) < 0.001f &&
                   std::fabs(stationary_common_current_error -
                             kCurrentError) < 0.001f &&
                   faster_common_previous_error >
                       stationary_common_previous_error + 0.50f &&
                   faster_common_previous_error <= config.deadzone_pixels,
               "common-translation 成对夹具必须保持框内 reference 与当前完整"
               "误差相同，只让 Track 更快朝零，prev/current/ref=" +
                   std::to_string(stationary_common_previous_error) + "/" +
                   std::to_string(faster_common_previous_error) + "/" +
                   std::to_string(stationary_common_current_error) + "/" +
                   std::to_string(faster_common_current_error) + "/" +
                   std::to_string(reference_x(faster_common.previous)) + "/" +
                   std::to_string(reference_x(faster_common.current)));
        // filtered是PI阶段；最终desired另含M，二者之差不能独立度量阻尼。
        // 严格总请求降低由无M差异的faster_closing公有轨迹验证。
        const float stationary_common_slope =
            stationary_common.current.control.error_derivative_x_source_pixels_per_second;
        const float faster_common_slope =
            faster_common.current.control.error_derivative_x_source_pixels_per_second;
        expect(std::isfinite(stationary_common_slope) &&
                   std::isfinite(faster_common_slope) &&
                   faster_common_slope < stationary_common_slope && faster_common_slope < 0.0f &&
                   std::isfinite(stationary_common.current.control.desired_x_counts) &&
                   std::isfinite(faster_common.current.control.desired_x_counts) &&
                   stationary_common.current.control.desired_x_counts >= 0.0f &&
                   faster_common.current.control.desired_x_counts >= 0.0f &&
                   stationary_common.current.command.dx_counts * stationary_common_current_error >= 0.0f &&
                   faster_common.current.command.dx_counts * faster_common_current_error >= 0.0f &&
                   stationary_common.current.command.dy_counts == 0 &&
                   faster_common.current.command.dy_counts == 0 &&
                   std::hypot(static_cast<float>(stationary_common.current.command.dx_counts),
                              static_cast<float>(stationary_common.current.command.dy_counts)) <=
                       config.max_counts_per_frame &&
                   std::hypot(
                       static_cast<float>(faster_common.current.command.dx_counts),
                       static_cast<float>(faster_common.current.command.dy_counts)) <=
                       config.max_counts_per_frame,
               "框内reference不变时，共同closing必须提供更负的实测导数证据，"
               "不得反向、改变 Y 或提高 14-count 上限，damping/request/cmd=" +
                   std::to_string(stationary_common_damping) + "/" +
                   std::to_string(faster_common_damping) + "/" +
                   std::to_string(stationary_common.current.control.
                                      desired_x_counts) + "/" +
                   std::to_string(faster_common.current.control.
                                      desired_x_counts) + "/" +
                   std::to_string(stationary_common.current.command.dx_counts) +
                   "/" +
                   std::to_string(faster_common.current.command.dx_counts) + "/" +
                   std::to_string(stationary_common.current.command.dy_counts) +
                   "/" +
                   std::to_string(faster_common.current.command.dy_counts));
    }
}

void test_delayed_partial_visibility_closed_loop_preserves_real_reversals(
        bool record_completion = false) {
    constexpr int kFrameCount = 240;
    constexpr int kSegmentFrameCount = 80;
    constexpr int kActuationDelayFrames = 4;
    constexpr float kFrameSeconds = 1.0f / 240.0f;
    constexpr float kFullWidthRatio = 0.14f;
    constexpr float kPartialWidthRatio = 0.70f;
    constexpr std::array<float, 3> kMotionRatiosPerSecond{
        0.75f, -0.75f, 0.75f};
    struct Trace {
        float error_p95_ratio = 0.0f;
        float base_second_p95_ratio = 0.0f;
        int command_reversals = 0;
        int expected_true_reversals = 0;
        int completed_true_reversals = 0;
        int wrong_direction_commands_after_base_crossing = 0;
        int maximum_reverse_latency_frames = 0;
        int identity_changes = 0;
        int left_partial_confirmed_frames = 0;
        int right_partial_confirmed_frames = 0;
        int first_full_recovery_frames = 0;
        int second_full_recovery_frames = 0;
        std::string first_reversal_context;
        std::string reversal_contexts;
    };
    const auto base =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    const auto percentile = [](const std::vector<float>& values,
                               float fraction) {
        return values[std::min(
            values.size() - 1,
            static_cast<std::size_t>(values.size() * fraction))];
    };

    const auto run_case = [&](float roi_scale, bool partial_enabled) {
        AimConfig config;
        config.min_confirmed_hits = 1;
        config.deadzone_pixels = 1.5f;
        config.smoothing = 0.475f;
        // 同设备源像素口径保持反馈比例与死区；ROI 表示变化由 frame 比例承担。
        config.counts_per_pixel_x = 0.425f;
        config.counts_per_pixel_y = 0.40f;
        config.max_counts_per_frame = 14.0f;
        config.acquisition_range_percent = 100.0f;
        config.body_aim_height_ratio = 0.50f;
        config.enable_prediction = false;
        config.enable_delay_compensation = true;
        config.control_delay_ms = 15.0f;
        config.max_delay_compensation_ms = 44.0f;
        config.max_delay_compensation_percent = 15.0f;
        Aim aim(config);
        Trace trace;
        std::array<int, kActuationDelayFrames> delayed_commands{};
        const float roi_width = 320.0f * roi_scale;
        const float control_center_x = roi_width * 0.5f;
        const float full_width = roi_width * kFullWidthRatio;
        const float partial_width = full_width * kPartialWidthRatio;
        float world_target_x = roi_width * 0.075f;
        float camera_x = 0.0f;
        std::uint64_t track_id = 0;
        int previous_command_sign = 0;
        int active_reverse_direction = 0;
        int active_reverse_base_crossing_frame = -1;
        std::vector<float> normalized_errors;
        std::vector<float> normalized_base_points;

        for (int index = 0; index < kFrameCount; ++index) {
            camera_x += delayed_commands[index % kActuationDelayFrames] /
                config.counts_per_pixel_x * 0.20f * roi_scale;
            delayed_commands[index % kActuationDelayFrames] = 0;
            const int segment = std::min(
                static_cast<int>(kMotionRatiosPerSecond.size()) - 1,
                index / kSegmentFrameCount);
            const float motion_ratio_per_second =
                kMotionRatiosPerSecond[static_cast<std::size_t>(segment)];
            if (index > 0 && index % kSegmentFrameCount == 0) {
                active_reverse_direction =
                    motion_ratio_per_second < 0.0f ? -1 : 1;
                active_reverse_base_crossing_frame = -1;
                ++trace.expected_true_reversals;
            }
            world_target_x +=
                motion_ratio_per_second * roi_width * kFrameSeconds;
            const float observed_x =
                control_center_x + world_target_x - camera_x;
            const bool left_partial =
                partial_enabled && index >= 44 && index < 60;
            const bool right_partial =
                partial_enabled && index >= 124 && index < 140;
            float observation_center_x = observed_x;
            float observation_width = full_width;
            if (left_partial) {
                // 保持完整框左边界，仅内收右边界。
                observation_width = partial_width;
                observation_center_x = observed_x -
                    (full_width - partial_width) * 0.5f;
            } else if (right_partial) {
                // 保持完整框右边界，仅内收左边界。
                observation_width = partial_width;
                observation_center_x = observed_x +
                    (full_width - partial_width) * 0.5f;
            }

            AimFrame frame = make_frame(
                static_cast<std::uint64_t>(index + 1),
                base + std::chrono::microseconds(
                    static_cast<long long>(index) * 4167));
            frame.roi_width = static_cast<int>(roi_width);
            frame.roi_height = static_cast<int>(roi_width);
            frame.control_center_x = control_center_x;
            frame.source_pixels_per_roi_pixel_x = 1.0f / roi_scale;
            frame.source_pixels_per_roi_pixel_y = 1.0f / roi_scale;
            frame.control_center_y = roi_width * 0.5f;
            frame.control_at =
                frame.captured_at + std::chrono::milliseconds(1);
            frame.lock_active = true;
            frame.detections = {body_box(
                observation_center_x, roi_width * 0.5f,
                observation_width, roi_width * 0.28f)};
            const AimResult result = aim.process(frame);
            expect(result.status == AimStatus::SUCCESS && result.has_target,
                   "左右半身、完整框恢复及真实反转闭环必须逐帧保留目标");
            if (record_completion && result.has_command) {
                expect(aim.record_backend_completed_command(
                           frame.sequence,
                           frame.control_at + std::chrono::microseconds(100),
                           result.command.dx_counts, result.command.dy_counts),
                       "带完成库存的半身反转镜像必须只确认本次请求");
            }
            if (!result.has_target) continue;
            if (track_id == 0) track_id = result.target.track_id;
            if (result.target.track_id != track_id) ++trace.identity_changes;
            const int command_x = result.has_command
                ? result.command.dx_counts : 0;
            if (result.has_command) {
                delayed_commands[index % kActuationDelayFrames] = command_x;
            }

            const float tracked_width =
                result.target.x2 - result.target.x1;
            if (left_partial && index >= 47 &&
                tracked_width <= full_width * 0.82f) {
                ++trace.left_partial_confirmed_frames;
            }
            if (right_partial && index >= 127 &&
                tracked_width <= full_width * 0.82f) {
                ++trace.right_partial_confirmed_frames;
            }
            if (partial_enabled && index >= 64 && index < 80 &&
                tracked_width >= full_width * 0.90f) {
                ++trace.first_full_recovery_frames;
            }
            if (partial_enabled && index >= 144 && index < 160 &&
                tracked_width >= full_width * 0.90f) {
                ++trace.second_full_recovery_frames;
            }

            if (active_reverse_direction != 0) {
                const float normalized_base_error =
                    (result.target.base_aim_x - control_center_x) / roi_width;
                if (active_reverse_base_crossing_frame < 0 &&
                    normalized_base_error * active_reverse_direction >
                        0.007f) {
                    active_reverse_base_crossing_frame = index;
                }
                if (active_reverse_base_crossing_frame >= 0) {
                    if (command_x * active_reverse_direction > 0) {
                        const int latency =
                            index - active_reverse_base_crossing_frame;
                        trace.maximum_reverse_latency_frames = std::max(
                            trace.maximum_reverse_latency_frames, latency);
                        if (trace.first_reversal_context.empty()) {
                            trace.first_reversal_context =
                                "frame=" + std::to_string(index) +
                                ",latency=" + std::to_string(latency) +
                                ",cmd=" + std::to_string(command_x) +
                                ",base_ratio=" +
                                std::to_string(normalized_base_error) +
                                ",width_ratio=" +
                                std::to_string(tracked_width / full_width);
                        }
                        active_reverse_direction = 0;
                        ++trace.completed_true_reversals;
                    } else if (command_x != 0) {
                        ++trace.wrong_direction_commands_after_base_crossing;
                    }
                }
            }
            if (index >= 20 && command_x != 0) {
                const int command_sign = command_x < 0 ? -1 : 1;
                if (previous_command_sign != 0 &&
                    command_sign != previous_command_sign) {
                    ++trace.command_reversals;
                    trace.reversal_contexts +=
                        "frame=" + std::to_string(index) +
                        ",cmd=" + std::to_string(command_x) +
                        ",base=" + std::to_string(
                            result.target.base_aim_x - control_center_x) +
                        ",delay=" + std::to_string(
                            result.target.delay_compensation_x) +
                        ",ff=" + std::to_string(
                            result.control.feedforward_x_counts) + ";";
                }
                previous_command_sign = command_sign;
            }
            if (index >= 20) {
                normalized_errors.push_back(
                    std::fabs(world_target_x - camera_x) / roi_width);
                normalized_base_points.push_back(
                    result.target.base_aim_x / roi_width);
            }
        }

        std::vector<float> normalized_base_seconds;
        for (std::size_t index = 2;
             index < normalized_base_points.size(); ++index) {
            normalized_base_seconds.push_back(std::fabs(
                normalized_base_points[index] -
                2.0f * normalized_base_points[index - 1] +
                normalized_base_points[index - 2]));
        }
        std::sort(normalized_errors.begin(), normalized_errors.end());
        std::sort(normalized_base_seconds.begin(),
                  normalized_base_seconds.end());
        trace.error_p95_ratio = percentile(normalized_errors, 0.95f);
        trace.base_second_p95_ratio =
            percentile(normalized_base_seconds, 0.95f);
        return trace;
    };

    const Trace fixed = run_case(1.0f, false);
    const Trace partial = run_case(1.0f, true);
    const Trace doubled_partial = run_case(2.0f, true);
    expect(kPartialWidthRatio <= 0.75f &&
               fixed.expected_true_reversals == 2 &&
               fixed.completed_true_reversals == 2 &&
               fixed.command_reversals == 2 &&
               fixed.wrong_direction_commands_after_base_crossing == 0,
           "固定框闭环对照必须先稳定完成两次真实反转且没有额外往返，"
           "预期/完成/命令反转/过线错向=" +
               std::to_string(fixed.expected_true_reversals) + "/" +
               std::to_string(fixed.completed_true_reversals) + "/" +
               std::to_string(fixed.command_reversals) + "/" +
               std::to_string(
                   fixed.wrong_direction_commands_after_base_crossing));
    const auto partial_contract_holds = [](const Trace& trace) {
        return trace.expected_true_reversals == 2 &&
            trace.completed_true_reversals == 2 &&
            trace.command_reversals == 2 &&
            trace.wrong_direction_commands_after_base_crossing == 0 &&
            trace.maximum_reverse_latency_frames <= 10 &&
            trace.identity_changes == 0 &&
            trace.left_partial_confirmed_frames >= 8 &&
            trace.right_partial_confirmed_frames >= 8 &&
            trace.first_full_recovery_frames >= 12 &&
            trace.second_full_recovery_frames >= 12 &&
            trace.error_p95_ratio <= 0.08f &&
            trace.base_second_p95_ratio <= 0.02f;
    };
    expect(
        partial_contract_holds(partial) &&
            partial_contract_holds(doubled_partial) &&
            partial.command_reversals == fixed.command_reversals &&
            partial.error_p95_ratio - fixed.error_p95_ratio <= 0.04f &&
            std::fabs(partial.error_p95_ratio -
                      doubled_partial.error_p95_ratio) <= 0.005f &&
            std::fabs(partial.base_second_p95_ratio -
                      doubled_partial.base_second_p95_ratio) <= 0.001f &&
            std::abs(partial.maximum_reverse_latency_frames -
                     doubled_partial.maximum_reverse_latency_frames) <= 1,
        "稳定真实闭环中的左/右半身必须以不超过 75% 的宽度确认，恢复完整"
        "框后两次真实水平反转不得漏发或产生额外往返，且 320/640 ROI"
        " 必须比例同构；320预期/完成/反转/错向/延迟/身份/左半/右半/"
        "恢复1/恢复2/误差P95/基础D2P95，640对应值=" +
            std::to_string(partial.expected_true_reversals) + "/" +
            std::to_string(partial.completed_true_reversals) + "/" +
            std::to_string(partial.command_reversals) + "/" +
            std::to_string(
                partial.wrong_direction_commands_after_base_crossing) + "/" +
            std::to_string(partial.maximum_reverse_latency_frames) + "/" +
            std::to_string(partial.identity_changes) + "/" +
            std::to_string(partial.left_partial_confirmed_frames) + "/" +
            std::to_string(partial.right_partial_confirmed_frames) + "/" +
            std::to_string(partial.first_full_recovery_frames) + "/" +
            std::to_string(partial.second_full_recovery_frames) + "/" +
            std::to_string(partial.error_p95_ratio) + "/" +
            std::to_string(partial.base_second_p95_ratio) + ";" +
            std::to_string(doubled_partial.expected_true_reversals) + "/" +
            std::to_string(doubled_partial.completed_true_reversals) + "/" +
            std::to_string(doubled_partial.command_reversals) + "/" +
            std::to_string(
                doubled_partial.wrong_direction_commands_after_base_crossing) +
            "/" + std::to_string(
                doubled_partial.maximum_reverse_latency_frames) + "/" +
            std::to_string(doubled_partial.identity_changes) + "/" +
            std::to_string(
                doubled_partial.left_partial_confirmed_frames) + "/" +
            std::to_string(
                doubled_partial.right_partial_confirmed_frames) + "/" +
            std::to_string(
                doubled_partial.first_full_recovery_frames) + "/" +
            std::to_string(
                doubled_partial.second_full_recovery_frames) + "/" +
            std::to_string(doubled_partial.error_p95_ratio) + "/" +
            std::to_string(doubled_partial.base_second_p95_ratio) +
            "，320首反转=" + partial.first_reversal_context +
            "，640首反转=" + doubled_partial.first_reversal_context +
            "，320全部反转=" + partial.reversal_contexts +
            "，640全部反转=" + doubled_partial.reversal_contexts);
}

void test_delayed_left_motion_quantizes_from_world_feedforward() {
    constexpr float kFrameSeconds = 1.0f / 240.0f;
    constexpr int kActuationDelayFrames = 4;
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.50f;
    config.counts_per_pixel_x = 0.40f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 12.0f;
    config.acquisition_range_percent = 100.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 16.0f;
    config.max_delay_compensation_percent = 15.0f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    std::array<int, kActuationDelayFrames> delayed_commands{};
    float world_target_x = -24.0f;
    float camera_x = 0.0f;
    int consecutive_no_command = 0;
    int maximum_no_command = 0;
    int base_only_frames = 0;

    for (int index = 0; index < 960; ++index) {
        camera_x += delayed_commands[index % kActuationDelayFrames] /
            config.counts_per_pixel_x * 0.20f;
        delayed_commands[index % kActuationDelayFrames] = 0;
        const float target_velocity = (index / 120) % 2 == 0
            ? -480.0f : -180.0f;
        world_target_x += target_velocity * kFrameSeconds;
        const float observed_error = world_target_x - camera_x;
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(
                static_cast<long long>(index * 1000000.0f / 240.0f)));
        frame.control_at = frame.captured_at + std::chrono::milliseconds(1);
        frame.lock_active = true;
        frame.detections = {body(160.0f + observed_error, 160.0f)};
        const AimResult result = aim.process(frame);
        if (result.has_command) {
            delayed_commands[index % kActuationDelayFrames] =
                result.command.dx_counts;
            consecutive_no_command = 0;
        } else if (index >= 480) {
            ++consecutive_no_command;
            maximum_no_command = std::max(
                maximum_no_command, consecutive_no_command);
        }
        if (index >= 480 && result.has_target &&
            !result.target.delay_compensation_active &&
            std::fabs(result.target.delay_compensation_x) < 0.001f &&
            std::fabs(result.target.delay_compensation_y) < 0.001f &&
            std::fabs(result.target.aim_x - result.target.base_aim_x) <
                0.001f &&
            std::fabs(result.target.aim_y - result.target.base_aim_y) <
                0.001f &&
            result.target.aim_x >= result.target.x1 &&
            result.target.aim_x <= result.target.x2 &&
            result.target.aim_y >= result.target.y1 &&
            result.target.aim_y <= result.target.y2) {
            ++base_only_frames;
        }
    }

    expect(base_only_frames == 480,
           "prediction 关闭的左移追踪必须始终直接控制框内基础特征，"
           "不能再由闭环命令历史制造反向延迟端点，满足帧=" +
               std::to_string(base_only_frames));
    expect(maximum_no_command <= 1,
           "左移闭环的连续 PI 不得周期停发，最长停发=" +
               std::to_string(maximum_no_command));
}

// 公开目标由当前基础点与有资格的预测前探组成；命令库存属于控制内部记账。
void expect_public_base_forecast(const AimResult& result, float command_cap) {
    expect(result.status == AimStatus::SUCCESS && result.has_target &&
               std::isfinite(result.target.aim_x) &&
               std::isfinite(result.target.aim_y) &&
               std::isfinite(result.target.base_aim_x) &&
               std::isfinite(result.target.base_aim_y) &&
               std::isfinite(result.target.delay_compensated_aim_x) &&
               std::isfinite(result.target.delay_compensated_aim_y) &&
               std::isfinite(result.target.lead_x) &&
               std::isfinite(result.target.lead_y) &&
               !result.target.delay_compensation_active &&
               std::fabs(result.target.delay_compensation_x) <= 0.001f &&
               std::fabs(result.target.delay_compensation_y) <= 0.001f &&
               std::fabs(result.target.aim_x - result.target.base_aim_x -
                         result.target.lead_x) <= 0.01f &&
               std::fabs(result.target.aim_y - result.target.base_aim_y -
                         result.target.lead_y) <= 0.01f &&
               std::hypot(static_cast<float>(result.command.dx_counts),
                          static_cast<float>(result.command.dy_counts)) <= command_cap,
           "公开基础点与预测前探必须保留有效目标、有限几何和二维命令上限");
}

void test_tracking_pi_is_separate_from_prediction_projection() {
    const auto run_axis = [](bool prediction_enabled, bool vertical) {
        AimConfig config;
        config.min_confirmed_hits = 1;
        config.deadzone_pixels = 0.0f;
        config.smoothing = 1.0f;
        config.counts_per_pixel_x = 1.0f;
        config.counts_per_pixel_y = 1.0f;
        config.max_counts_per_frame = 100.0f;
        config.acquisition_range_percent = 150.0f;
        config.enable_delay_compensation = true;
        config.control_delay_ms = 15.0f;
        config.max_delay_compensation_ms = 44.0f;
        config.max_delay_compensation_percent = 50.0f;
        config.enable_prediction = prediction_enabled;
        FixedCameraPredictionAim aim(config);
        const auto base = std::chrono::steady_clock::now() +
            std::chrono::seconds(1);

        AimFrame first = make_frame(1, base);
        first.lock_active = true;
        first.detections = {vertical
            ? body(160.0f, 182.0f)
            : body(180.0f, 172.0f)};
        const AimResult issued = aim.process(first);
        AimFrame second = make_frame(
            2, base + std::chrono::milliseconds(4));
        second.lock_active = true;
        second.detections = first.detections;
        const AimResult pending = aim.process(second);
        return std::pair{issued, pending};
    };

    const auto [tracking_x_issued, tracking_x] = run_axis(false, false);
    const auto [tracking_y_issued, tracking_y] = run_axis(false, true);
    const auto [prediction_x_issued, prediction_x] = run_axis(true, false);
    const auto [prediction_y_issued, prediction_y] = run_axis(true, true);
    const auto tracking_is_base_only = [](const AimResult& result) {
        return result.has_target &&
            !result.target.delay_compensation_active &&
            std::fabs(result.target.delay_compensation_x) < 0.001f &&
            std::fabs(result.target.delay_compensation_y) < 0.001f &&
            std::fabs(result.target.aim_x - result.target.base_aim_x) <
                0.001f &&
            std::fabs(result.target.aim_y - result.target.base_aim_y) <
                0.001f;
    };
    expect(tracking_x_issued.has_command && tracking_y_issued.has_command &&
               tracking_is_base_only(tracking_x) &&
               tracking_is_base_only(tracking_y),
           "prediction 关闭时 X/Y 追踪都必须直接控制框内基础特征，"
           "不得消费闭环命令历史形成延迟端点");

    const float prediction_x_response =
        -prediction_x.target.delay_compensation_x /
        static_cast<float>(prediction_x_issued.command.dx_counts);
    const float prediction_y_response =
        -prediction_y.target.delay_compensation_y /
        static_cast<float>(prediction_y_issued.command.dy_counts);
    std::cout << "HISTORICAL pending_profile15=" <<
        (std::fabs(prediction_x_response - 0.15f) < 0.001f &&
         std::fabs(prediction_y_response - 0.15f) < 0.001f) << '\n';
    expect_public_base_forecast(prediction_x, 100.0f);
    expect_public_base_forecast(prediction_y, 100.0f);
    // 当前接口只公开X净库存；Y保留首发非零、基础几何与无伪预测覆盖。
    // 旧Y公开投影比例不能替代未公开的Y库存证据。
    expect(prediction_x_issued.has_command && prediction_x_issued.command.dx_counts != 0 &&
               prediction_y_issued.has_command && prediction_y_issued.command.dy_counts != 0 &&
               tracking_is_base_only(prediction_x) && tracking_is_base_only(prediction_y) &&
               std::fabs(prediction_x.control.pending_net_x_counts -
                         prediction_x_issued.command.dx_counts) <= 0.001f,
           "两轴实际请求后静态目标不得因自身库存产生公开预测，X库存仍须存在");
}

void test_base_tracking_quantization_has_no_speed_threshold() {
    struct Sample {
        float velocity_x = 0.0f;
        float desired_x = 0.0f;
        int command_x = 0;
    };
    const auto run_case = [](float motion_per_frame) {
        AimConfig config;
        config.min_confirmed_hits = 1;
        config.deadzone_pixels = 0.0f;
        config.smoothing = 1.0f;
        config.counts_per_pixel_x = 0.40f;
        config.counts_per_pixel_y = 0.40f;
        config.max_counts_per_frame = 12.0f;
        config.acquisition_range_percent = 150.0f;
        config.enable_delay_compensation = false;
        config.enable_prediction = false;
        Aim aim(config);
        const auto base = std::chrono::steady_clock::now() +
            std::chrono::seconds(1);
        AimResult result;
        for (int index = 0; index < 2; ++index) {
            const float target_x = 160.0f + motion_per_frame * index;
            AimFrame frame = make_frame(
                static_cast<std::uint64_t>(index + 1),
                base + std::chrono::microseconds(
                    static_cast<long long>(index) * 4167));
            frame.control_center_x = target_x - 1.0f;
            frame.control_center_y = 160.0f;
            frame.lock_active = true;
            frame.detections = {body(target_x, 172.0f)};
            result = aim.process(frame);
            expect(result.status == AimStatus::SUCCESS && result.has_target,
                   "基础追踪速度阈值删除测试必须逐帧保留确认目标");
        }
        return Sample{
            result.target.velocity_x,
            result.control.desired_x_counts,
            result.has_command ? result.command.dx_counts : 0};
    };
    const Sample below_old_threshold = run_case(0.40f);
    const Sample above_old_threshold = run_case(0.50f);
    expect(below_old_threshold.velocity_x < 10.0f &&
               above_old_threshold.velocity_x > 10.0f &&
               below_old_threshold.desired_x > 0.0f &&
               below_old_threshold.desired_x < 1.0f &&
               above_old_threshold.desired_x > 0.0f &&
               above_old_threshold.desired_x < 1.0f,
           "删除测试必须让同一亚整数需求位于旧 10 px/s 判据两侧");
    expect(below_old_threshold.command_x == 1 &&
               above_old_threshold.command_x == 1,
           "固定 320 ROI 的同向几何运动不得因跨过旧速度阈值改变亚整数分摊");
}

void test_delayed_tracking_distributes_subcount_x_without_touching_y() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.smoothing = 1.0f;
    // 保留原80+80与半count门；降低输入位置增益以隔离真正亚半整数请求。
    config.counts_per_pixel_x = 0.025f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 14.0f;
    config.acquisition_range_percent = 150.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = false;
    Aim aim(config);
    auto control_at =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    std::uint64_t sequence = 1;

    struct Phase {
        float shaped_sum = 0.0f;
        int command_sum = 0;
        int nonzero_commands = 0;
        int opposite_commands = 0;
        int nonzero_y_commands = 0;
        bool all_requests_subcount = true;
        float maximum_request = 0.0f;
    };
    const auto run_phase = [&](float control_center_x, float direction) {
        Phase phase;
        for (int index = 0; index < 80; ++index) {
            AimFrame frame = make_frame(sequence++, control_at);
            control_at += std::chrono::microseconds(4167);
            frame.control_at = frame.captured_at +
                std::chrono::milliseconds(1);
            frame.control_center_x = control_center_x;
            frame.control_center_y = 160.0f;
            frame.lock_active = true;
            frame.detections = {body(160.0f, 172.0f)};
            const AimResult result = aim.process(frame);
            expect(result.status == AimStatus::SUCCESS && result.has_target &&
                       result.control.evaluated,
                   "tracking 亚计数量化回归必须逐帧经公开 Aim seam 求值");
            if (!result.has_target || !result.control.evaluated) continue;

            const float shaped_x = result.control.shaped_x_counts;
            phase.maximum_request = std::max(phase.maximum_request, std::fabs(shaped_x));
            const int command_x = result.has_command
                ? result.command.dx_counts : 0;
            const int command_y = result.has_command
                ? result.command.dy_counts : 0;
            if (std::fabs(shaped_x) > 0.001f) {
                phase.shaped_sum += shaped_x;
                phase.command_sum += command_x;
                phase.all_requests_subcount =
                    phase.all_requests_subcount &&
                    std::fabs(shaped_x) < 0.5f;
            }
            if (command_x != 0) ++phase.nonzero_commands;
            if (command_x * direction < 0.0f) ++phase.opposite_commands;
            if (command_y != 0) ++phase.nonzero_y_commands;
            if (result.has_command) {
                expect(aim.record_backend_completed_command(
                           frame.sequence,
                           frame.control_at + std::chrono::microseconds(100),
                           result.command.dx_counts,
                           result.command.dy_counts),
                       "tracking 亚计数量化回归必须写回同序列整数完成命令");
            }
        }
        return phase;
    };

    const Phase positive = run_phase(159.0f, 1.0f);
    const Phase negative = run_phase(161.0f, -1.0f);
    std::cout << "Subhalf maxima=" << positive.maximum_request << "/" << negative.maximum_request << '\n';
    expect(positive.all_requests_subcount && negative.all_requests_subcount &&
               positive.nonzero_commands > 0 &&
               negative.nonzero_commands > 0 &&
               positive.opposite_commands == 0 &&
               negative.opposite_commands == 0 &&
               positive.nonzero_y_commands == 0 &&
               negative.nonzero_y_commands == 0 &&
               std::fabs(positive.shaped_sum - positive.command_sum) < 0.5f &&
               std::fabs(negative.shaped_sum - negative.command_sum) < 0.5f,
           "prediction-off tracking 的同向亚计数 X 请求必须按最近整数跨帧"
           "分摊，换向不得继承旧向整数命令，且 Y 必须逐帧保持零；"
           "正向请求/命令/脉冲/反向/Y=" +
               std::to_string(positive.shaped_sum) + "/" +
               std::to_string(positive.command_sum) + "/" +
               std::to_string(positive.nonzero_commands) + "/" +
               std::to_string(positive.opposite_commands) + "/" +
               std::to_string(positive.nonzero_y_commands) +
               "，负向=" + std::to_string(negative.shaped_sum) + "/" +
               std::to_string(negative.command_sum) + "/" +
               std::to_string(negative.nonzero_commands) + "/" +
               std::to_string(negative.opposite_commands) + "/" +
               std::to_string(negative.nonzero_y_commands));

    for (int index = 0; index < 4; ++index) {
        AimFrame frame = make_frame(sequence++, control_at);
        control_at += std::chrono::microseconds(4167);
        frame.control_at = frame.captured_at +
            std::chrono::milliseconds(1);
        frame.control_center_x = 160.0f;
        frame.control_center_y = 160.0f;
        frame.lock_active = true;
        frame.detections = {body(160.0f, 172.0f)};
        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target &&
                   !result.has_command &&
                   std::fabs(
                       result.control.residual_before_quantization_x_counts) <
                       0.001f,
               "tracking X 到达零误差后必须立即清空量化残余，不能形成"
               "静态周期 1-count 命令");
    }
}

void test_delayed_tracking_subcount_residual_respects_output_lifecycle() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.smoothing = 1.0f;
    config.counts_per_pixel_x = 0.10f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 14.0f;
    config.acquisition_range_percent = 150.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = false;

    const auto base =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    Aim unlocked(config);
    for (int index = 0; index < 32; ++index) {
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(index * 4167));
        frame.control_at = frame.captured_at +
            std::chrono::milliseconds(1);
        frame.control_center_x = 159.0f;
        frame.control_center_y = 160.0f;
        frame.lock_active = false;
        frame.detections = {body(160.0f, 172.0f)};
        const AimResult result = unlocked.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target &&
                   result.control.evaluated && !result.has_command &&
                   std::fabs(
                       result.control.residual_before_quantization_x_counts) <
                       0.001f,
               "lock_active=false 的未按键 tracking 只能预计算原有亚计数"
               "请求，不得累计随后"
               "可能变成真实输出的量化残余");
    }
    AimFrame relocked = make_frame(
        33, base + std::chrono::microseconds(32 * 4167));
    relocked.control_at = relocked.captured_at +
        std::chrono::milliseconds(1);
    relocked.control_center_x = 159.0f;
    relocked.control_center_y = 160.0f;
    relocked.lock_active = true;
    relocked.detections = {body(160.0f, 172.0f)};
    const AimResult relocked_result = unlocked.process(relocked);
    expect(relocked_result.status == AimStatus::SUCCESS &&
               relocked_result.has_target &&
               std::fabs(relocked_result.control.
                   residual_before_quantization_x_counts) < 0.001f,
           "重新按键首帧不得继承未实际发送阶段的亚计数债务");

    AimConfig deadzone_config = config;
    deadzone_config.deadzone_pixels = 1.5f;
    Aim deadzone(deadzone_config);
    bool exercised_nonzero_residual = false;
    for (int index = 0; index < 32; ++index) {
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::seconds(1) +
                std::chrono::microseconds(index * 4167));
        frame.control_at = frame.captured_at +
            std::chrono::milliseconds(1);
        frame.control_center_x = 157.0f;
        frame.control_center_y = 160.0f;
        frame.lock_active = true;
        frame.detections = {body(160.0f, 172.0f)};
        const AimResult result = deadzone.process(frame);
        exercised_nonzero_residual = exercised_nonzero_residual ||
            std::fabs(result.control.
                residual_before_quantization_x_counts) > 0.01f;
    }
    AimFrame inside_deadzone = make_frame(
        33, base + std::chrono::seconds(1) +
            std::chrono::microseconds(32 * 4167));
    inside_deadzone.control_at = inside_deadzone.captured_at +
        std::chrono::milliseconds(1);
    inside_deadzone.control_center_x = 159.0f;
    inside_deadzone.control_center_y = 160.0f;
    inside_deadzone.lock_active = true;
    inside_deadzone.detections = {body(160.0f, 172.0f)};
    const AimResult deadzone_result = deadzone.process(inside_deadzone);
    expect(exercised_nonzero_residual &&
               deadzone_result.status == AimStatus::SUCCESS &&
               deadzone_result.has_target && !deadzone_result.has_command &&
               std::fabs(deadzone_result.control.
                   residual_before_quantization_x_counts) < 0.001f,
           "X 进入既有 deadzone 时必须清空已建立的量化残余，不能把"
           "跨帧 1-count 脉冲带回静态基础点");

    AimConfig limiter_config = config;
    limiter_config.counts_per_pixel_y = 1.0f;
    limiter_config.max_counts_per_frame = 1.0f;
    limiter_config.body_aim_height_ratio = 0.5f;
    Aim limiter(limiter_config);
    bool exercised_integer_limiter = false;
    std::uint64_t limiter_sequence = 1;
    auto limiter_time = base + std::chrono::seconds(2);
    float limited_shaped_x = 0.0f;
    float limited_residual_before = 0.0f;
    int limited_rounded_x = 0;
    int limited_command_y = 0;
    for (int index = 0; index < 16; ++index) {
        AimFrame frame = make_frame(limiter_sequence++, limiter_time);
        limiter_time += std::chrono::microseconds(4167);
        frame.control_at = frame.captured_at +
            std::chrono::milliseconds(1);
        frame.control_center_x = 159.0f;
        frame.control_center_y = 160.0f;
        frame.lock_active = true;
        frame.detections = {body(160.0f, 160.8f)};
        const AimResult result = limiter.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target &&
                   result.control.evaluated && result.has_command,
               "量化残余限幅回归必须经公开 Aim seam 产生 Y 命令");
        if (!result.has_target || !result.control.evaluated) continue;

        limited_shaped_x = result.control.shaped_x_counts;
        limited_residual_before =
            result.control.residual_before_quantization_x_counts;
        limited_rounded_x = static_cast<int>(std::lround(
            limited_shaped_x + limited_residual_before));
        limited_command_y = result.command.dy_counts;
        exercised_integer_limiter =
            limited_rounded_x != 0 && result.command.dx_counts == 0 &&
            std::abs(result.command.dy_counts) == 1;
        expect(std::hypot(
                   static_cast<float>(result.command.dx_counts),
                   static_cast<float>(result.command.dy_counts)) <=
                   limiter_config.max_counts_per_frame,
               "量化残余测试仍必须保持二维 1-count 欧氏上限");
        if (result.has_command) {
            expect(limiter.record_backend_completed_command(
                       frame.sequence,
                       frame.control_at + std::chrono::microseconds(100),
                       result.command.dx_counts,
                       result.command.dy_counts),
                   "量化残余限幅回归必须写回同序列完成命令");
        }
        if (exercised_integer_limiter) break;
    }

    AimFrame released = make_frame(limiter_sequence, limiter_time);
    released.control_at = released.captured_at +
        std::chrono::milliseconds(1);
    released.control_center_x = 159.0f;
    released.control_center_y = 160.0f;
    released.lock_active = true;
    released.detections = {body(160.0f, 160.0f)};
    const AimResult released_result = limiter.process(released);
    expect(exercised_integer_limiter &&
               released_result.status == AimStatus::SUCCESS &&
               released_result.has_target &&
               std::abs(released_result.command.dy_counts) == 0 &&
               std::fabs(released_result.control.shaped_x_counts) < 0.5f &&
               std::fabs(released_result.control.
                   residual_before_quantization_x_counts) < 0.001f &&
               released_result.command.dx_counts == 0,
           "Y 占满整数预算并拒绝 X 时必须丢弃 saturation 差；Y 释放"
           "后的首帧不得补发旧 X，limit shaped/residual/rounded/dy=" +
               std::to_string(limited_shaped_x) + "/" +
               std::to_string(limited_residual_before) + "/" +
               std::to_string(limited_rounded_x) + "/" +
               std::to_string(limited_command_y) +
               "，release shaped/residual/dx/dy=" +
               std::to_string(released_result.control.shaped_x_counts) +
               "/" + std::to_string(released_result.control.
                   residual_before_quantization_x_counts) + "/" +
               std::to_string(released_result.command.dx_counts) + "/" +
               std::to_string(released_result.command.dy_counts));
}

void test_delay_shaping_has_no_speed_threshold_before_prediction() {
    struct Sample {
        float velocity_x = 0.0f;
        float shaped_x = 0.0f;
        bool lead_active = false;
    };
    const auto run_case = [](float motion_per_frame) {
        AimConfig config;
        config.min_confirmed_hits = 1;
        config.deadzone_pixels = 0.0f;
        config.smoothing = 1.0f;
        config.counts_per_pixel_x = 1.0f;
        config.counts_per_pixel_y = 1.0f;
        config.max_counts_per_frame = 20.0f;
        config.acquisition_range_percent = 150.0f;
        config.body_aim_height_ratio = 0.50f;
        config.enable_delay_compensation = true;
        config.control_delay_ms = 15.0f;
        config.max_delay_compensation_ms = 16.0f;
        config.max_delay_compensation_percent = 50.0f;
        config.enable_prediction = true;
        Aim aim(config);
        const auto base = std::chrono::steady_clock::now() +
            std::chrono::seconds(1);
        AimResult result;
        for (int index = 0; index < 3; ++index) {
            const float target_x =
                160.0f + motion_per_frame * static_cast<float>(index);
            AimFrame frame = make_frame(
                static_cast<std::uint64_t>(index + 1),
                base + std::chrono::microseconds(
                    static_cast<long long>(index) * 4167));
            frame.control_at = frame.captured_at +
                std::chrono::milliseconds(1);
            frame.control_center_x = index < 2 ? target_x : target_x - 20.0f;
            frame.control_center_y = 160.0f;
            frame.lock_active = false;
            frame.detections = {body(target_x, 160.0f)};
            result = aim.process(frame);
            expect(result.status == AimStatus::SUCCESS && result.has_target,
                   "延迟整形删除测试必须逐帧保留确认目标");
        }
        return Sample{
            result.target.velocity_x,
            result.control.shaped_x_counts,
            result.target.lead_active};
    };

    const Sample below_old_threshold = run_case(0.30f);
    const Sample above_old_threshold = run_case(1.00f);
    expect(below_old_threshold.velocity_x < 20.0f &&
               above_old_threshold.velocity_x > 20.0f &&
               !below_old_threshold.lead_active &&
               !above_old_threshold.lead_active,
           "删除测试必须只覆盖 prediction 建立前的旧 20 px/s 延迟整形两侧，"
           "速度=" + std::to_string(below_old_threshold.velocity_x) + "/" +
               std::to_string(above_old_threshold.velocity_x) +
               "，lead=" + std::to_string(below_old_threshold.lead_active) +
               "/" + std::to_string(above_old_threshold.lead_active));
    expect(std::fabs(below_old_threshold.shaped_x -
                     above_old_threshold.shaped_x) <= 1.5f,
           "相同 20-count 误差阶跃不得因目标速度跨过旧 20 px/s 判据切换延迟整形，"
           "慢/快=" + std::to_string(below_old_threshold.shaped_x) + "/" +
               std::to_string(above_old_threshold.shaped_x));
}

void test_prediction_state_is_invariant_to_roi_representation_scale() {
    constexpr int kFrameCount = 480;
    constexpr int kFrameIntervalMicroseconds = 8000;
    enum class MotionKind { MOVING, ALTERNATING_NOISE, MONOTONIC_DRIFT };
    struct Trace {
        int active_frames = 0;
        bool y_source_contract = true;
        float maximum_axis_velocity = 0.0f;
        std::vector<bool> lead_active;
        std::vector<float> source_base_axis;
        std::vector<int> command_axis;
    };
    const auto run_case = [&](int representation_scale, bool vertical,
                              MotionKind motion) {
        AimConfig config;
        config.min_confirmed_hits = 1;
        config.deadzone_pixels = 1.5f;
        config.smoothing = 0.475f;
        config.counts_per_pixel_x = 0.40f;
        config.counts_per_pixel_y = 0.40f;
        config.max_counts_per_frame = 12.0f;
        config.acquisition_range_percent = 100.0f;
        config.body_aim_height_ratio = 0.50f;
        config.enable_delay_compensation = false;
        config.enable_prediction = true;
        FixedCameraPredictionAim aim(config);
        AimConfig basic_config=config;
        basic_config.enable_prediction=false;
        FixedCameraPredictionAim basic(basic_config);
        const auto base = std::chrono::steady_clock::now() +
            std::chrono::seconds(1);
        Trace trace;
        trace.lead_active.reserve(kFrameCount);
        trace.source_base_axis.reserve(kFrameCount);
        trace.command_axis.reserve(kFrameCount);
        for (int index = 0; index < kFrameCount; ++index) {
            const float elapsed_seconds =
                static_cast<float>(index * kFrameIntervalMicroseconds) /
                1000000.0f;
            float source_offset = 0.90f * elapsed_seconds;
            if (motion == MotionKind::ALTERNATING_NOISE) {
                source_offset = index % 2 == 0 ? 0.01f : -0.01f;
            } else if (motion == MotionKind::MONOTONIC_DRIFT) {
                source_offset = 0.02f * elapsed_seconds;
            }
            const float scale = static_cast<float>(representation_scale);
            AimFrame frame = make_frame(
                static_cast<std::uint64_t>(index + 1),
                base + std::chrono::microseconds(
                    static_cast<long long>(index) *
                    kFrameIntervalMicroseconds));
            frame.control_at = frame.captured_at +
                std::chrono::milliseconds(4);
            frame.roi_width = 320 * representation_scale;
            frame.roi_height = 320 * representation_scale;
            frame.control_center_x = 160.0f * scale;
            frame.control_center_y = 160.0f * scale;
            frame.source_pixels_per_roi_pixel_x = 1.0f / scale;
            frame.source_pixels_per_roi_pixel_y = 1.0f / scale;
            frame.lock_active = true;
            frame.detections = {body_box(
                (176.0f + (vertical ? 0.0f : source_offset)) * scale,
                (vertical ? 176.0f + source_offset : 160.0f) * scale,
                40.0f * scale, 80.0f * scale)};
            const AimResult result = aim.process(frame);
            if(vertical) {
                const AimResult reference=basic.process(frame);
                expect(reference.status==AimStatus::SUCCESS && reference.has_target,
                       "Y ROI基础对照必须合法并逐帧保留目标");
                trace.y_source_contract = trace.y_source_contract && reference.has_target &&
                    std::isfinite(result.target.lead_y) && std::fabs(result.target.lead_y/scale)<=0.001f &&
                    std::isfinite(result.target.aim_y) &&
                    std::fabs((result.target.aim_y-reference.target.aim_y)/scale)<=0.001f &&
                    result.command.dy_counts==reference.command.dy_counts;
            }
            expect(result.status == AimStatus::SUCCESS && result.has_target,
                   "ROI scale 等价测试必须逐帧命中 Aim::process");
            if (!result.has_target) continue;
            trace.active_frames += result.target.lead_active ? 1 : 0;
            trace.maximum_axis_velocity = std::max(
                trace.maximum_axis_velocity,
                std::fabs(vertical ? result.target.velocity_y :
                                     result.target.velocity_x));
            trace.lead_active.push_back(result.target.lead_active);
            trace.source_base_axis.push_back(
                (vertical ? result.target.base_aim_y :
                            result.target.base_aim_x) / scale);
            trace.command_axis.push_back(result.has_command
                ? (vertical ? result.command.dy_counts :
                              result.command.dx_counts)
                : 0);
        }
        return trace;
    };
    const auto check_axis = [&](bool vertical) {
        const Trace source = run_case(1, vertical, MotionKind::MOVING);
        const Trace enlarged = run_case(4, vertical, MotionKind::MOVING);
        int state_mismatches = 0;
        int command_mismatches = 0;
        float maximum_base_difference = 0.0f;
        for (std::size_t index = 0; index < source.lead_active.size(); ++index) {
            state_mismatches += source.lead_active[index] !=
                    enlarged.lead_active[index] ? 1 : 0;
            command_mismatches += source.command_axis[index] !=
                    enlarged.command_axis[index] ? 1 : 0;
            maximum_base_difference = std::max(
                maximum_base_difference,
                std::fabs(source.source_base_axis[index] -
                          enlarged.source_base_axis[index]));
        }
        const std::string axis = vertical ? "Y" : "X";
        std::cout << "ROI " << axis << " active=" << source.active_frames << "/" << enlarged.active_frames
                  << " state=" << state_mismatches << " command=" << command_mismatches
                  << " baseDelta=" << maximum_base_difference << " velocity=" << source.maximum_axis_velocity << "/" << enlarged.maximum_axis_velocity << '\n';
        expect(source.maximum_axis_velocity < 1.0f &&
                   enlarged.maximum_axis_velocity > 1.0f,
               axis + " scale pair 必须跨过旧 1 ROI px/s read");
        expect((vertical ? (source.y_source_contract && enlarged.y_source_contract) :
                    (source.active_frames >= kFrameCount / 2 &&
                     enlarged.active_frames >= kFrameCount / 2)) &&
                   state_mismatches == 0 && command_mismatches == 0 &&
                   maximum_base_difference <= 0.001f,
               axis + " 同一源几何不得因 ROI 尺度改变 prediction/命令");
        for (const MotionKind negative : {
                 MotionKind::ALTERNATING_NOISE,
                 MotionKind::MONOTONIC_DRIFT}) {
            const Trace negative_source = run_case(1, vertical, negative);
            const Trace negative_enlarged = run_case(4, vertical, negative);
            if(vertical) expect(negative_source.y_source_contract && negative_enlarged.y_source_contract,
                                "Y噪声/漂移的无来源基础目标与命令仍須等价");
            expect(negative_source.active_frames == 0 &&
                       negative_enlarged.active_frames == 0,
                   axis + " 静止噪声或亚 deadzone 漂移不得建立 prediction");
        }
    };
    check_axis(false);
    check_axis(true);
}

constexpr float kPredictionMotionEvidenceDeadzonePixels = 1.5f;

void test_prediction_motion_evidence_pauses_on_repeated_coordinates() {
    constexpr std::array<int, 3> kCadencesHertz{60, 120, 240};
    constexpr long long kReplayDurationMicroseconds = 2000000;
    constexpr float kMotionPixelsPerSecond = 1.50f;
    constexpr float kQuantizationStepPixels = 0.06f;
    constexpr float kQuantizationPlateauSeconds =
        kQuantizationStepPixels / kMotionPixelsPerSecond;
    constexpr float kSlowestSampleSeconds = 1.0f / 60.0f;
    constexpr float kNominalReleaseContractSeconds = 12.0f / 240.0f;
    constexpr float kActivationElapsedBudgetSeconds =
        kQuantizationPlateauSeconds + kSlowestSampleSeconds;
    constexpr long long kStaleHoldMicroseconds = 80000;
    constexpr float kPreHoldTargetPixels =
        kPredictionMotionEvidenceDeadzonePixels - 0.01f;
    constexpr float kResumeDisplacementPixels = 0.04f;
    static_assert(
        kQuantizationPlateauSeconds < kNominalReleaseContractSeconds);
    static_assert(
        kResumeDisplacementPixels >
        (kPredictionMotionEvidenceDeadzonePixels -
         kPreHoldTargetPixels) +
            kMotionPixelsPerSecond * kSlowestSampleSeconds);
    enum class Sampling { SMOOTH, QUANTIZED, STATIONARY };
    struct Trace {
        long long first_active_microseconds = -1;
        int active_frames = 0;
        std::uint64_t track_id = 0;
        bool stable_track_id = true;
    };
    const auto make_config = [] {
        AimConfig config;
        config.min_confirmed_hits = 1;
        config.deadzone_pixels =
            kPredictionMotionEvidenceDeadzonePixels;
        config.smoothing = 0.475f;
        config.counts_per_pixel_x = 0.40f;
        config.counts_per_pixel_y = 0.40f;
        config.max_counts_per_frame = 12.0f;
        config.acquisition_range_percent = 100.0f;
        config.body_aim_height_ratio = 0.50f;
        config.enable_delay_compensation = false;
        config.enable_prediction = true;
        return config;
    };
    const auto run_case = [&](int cadence_hertz, Sampling sampling) {
        FixedCameraPredictionAim aim(make_config());
        const auto base = std::chrono::steady_clock::now() +
            std::chrono::seconds(1);
        const long long frame_interval_microseconds =
            (1000000LL + cadence_hertz / 2) / cadence_hertz;
        Trace trace;
        for (long long elapsed_microseconds = 0;
             elapsed_microseconds <= kReplayDurationMicroseconds;
             elapsed_microseconds += frame_interval_microseconds) {
            const float elapsed_seconds =
                static_cast<float>(elapsed_microseconds) / 1000000.0f;
            const float continuous_displacement =
                kMotionPixelsPerSecond * elapsed_seconds;
            const float source_displacement = sampling == Sampling::STATIONARY
                ? 0.0f
                : sampling == Sampling::QUANTIZED
                    ? std::floor(
                          continuous_displacement /
                          kQuantizationStepPixels) *
                          kQuantizationStepPixels
                    : continuous_displacement;
            const float source_x = 176.0f + source_displacement;
            AimFrame frame = make_frame(
                static_cast<std::uint64_t>(
                    elapsed_microseconds / frame_interval_microseconds + 1),
                base + std::chrono::microseconds(
                    elapsed_microseconds));
            frame.control_at = frame.captured_at +
                std::chrono::milliseconds(4);
            frame.control_center_x = 160.0f;
            frame.control_center_y = 160.0f;
            frame.lock_active = true;
            frame.detections = {
                body_box(source_x, 160.0f, 40.0f, 80.0f)};
            const AimResult result = aim.process(frame);
            expect(result.status == AimStatus::SUCCESS && result.has_target,
                   "量化坐标 S2e 回放必须逐帧命中 Aim::process");
            if (!result.has_target) continue;
            if (trace.track_id == 0) {
                trace.track_id = result.target.track_id;
            } else {
                trace.stable_track_id = trace.stable_track_id &&
                    result.target.track_id == trace.track_id;
            }
            if (result.target.lead_active) {
                ++trace.active_frames;
                if (trace.first_active_microseconds < 0) {
                    trace.first_active_microseconds = elapsed_microseconds;
                }
            }
        }
        return trace;
    };
    struct StaleTrace {
        std::uint64_t track_id = 0;
        bool stable_track_id = true;
        int active_before_resume = 0;
        bool active_at_resume = false;
        float pre_hold_displacement_pixels = 0.0f;
        long long hold_microseconds = 0;
    };
    const auto run_stale_case = [&](int cadence_hertz) {
        FixedCameraPredictionAim aim(make_config());
        const auto base = std::chrono::steady_clock::now() +
            std::chrono::seconds(1);
        const long long frame_interval_microseconds =
            (1000000LL + cadence_hertz / 2) / cadence_hertz;
        StaleTrace trace;
        std::uint64_t sequence = 1;
        const auto process = [&](long long elapsed_microseconds,
                                 float source_displacement) {
            AimFrame frame = make_frame(
                sequence++, base +
                    std::chrono::microseconds(elapsed_microseconds));
            frame.control_at = frame.captured_at +
                std::chrono::milliseconds(4);
            frame.control_center_x = 160.0f;
            frame.control_center_y = 160.0f;
            frame.lock_active = true;
            frame.detections = {body_box(
                176.0f + source_displacement,
                160.0f, 40.0f, 80.0f)};
            const AimResult result = aim.process(frame);
            expect(result.status == AimStatus::SUCCESS && result.has_target,
                   "陈旧 gap S2e 回放必须逐帧命中 Aim::process");
            if (!result.has_target) return false;
            if (trace.track_id == 0) {
                trace.track_id = result.target.track_id;
            } else {
                trace.stable_track_id = trace.stable_track_id &&
                    result.target.track_id == trace.track_id;
            }
            return result.target.lead_active;
        };

        long long elapsed_microseconds = 0;
        while (true) {
            const float displacement = kMotionPixelsPerSecond *
                static_cast<float>(elapsed_microseconds) / 1000000.0f;
            if (displacement > kPreHoldTargetPixels) break;
            trace.pre_hold_displacement_pixels = displacement;
            trace.active_before_resume +=
                process(elapsed_microseconds, displacement) ? 1 : 0;
            elapsed_microseconds += frame_interval_microseconds;
        }
        const int hold_samples = static_cast<int>(
            (kStaleHoldMicroseconds + frame_interval_microseconds - 1) /
            frame_interval_microseconds);
        for (int index = 0; index < hold_samples; ++index) {
            trace.active_before_resume += process(
                elapsed_microseconds,
                trace.pre_hold_displacement_pixels) ? 1 : 0;
            elapsed_microseconds += frame_interval_microseconds;
        }
        trace.hold_microseconds =
            static_cast<long long>(hold_samples) *
            frame_interval_microseconds;
        trace.active_at_resume = process(
            elapsed_microseconds,
            trace.pre_hold_displacement_pixels +
                kResumeDisplacementPixels);
        return trace;
    };

    const long long activation_elapsed_budget_microseconds =
        static_cast<long long>(
            kActivationElapsedBudgetSeconds * 1000000.0f + 0.5f);
    for (const int cadence_hertz : kCadencesHertz) {
        const Trace smooth = run_case(cadence_hertz, Sampling::SMOOTH);
        const Trace quantized = run_case(
            cadence_hertz, Sampling::QUANTIZED);
        expect(smooth.track_id != 0 && quantized.track_id != 0 &&
                   smooth.stable_track_id && quantized.stable_track_id &&
                   smooth.first_active_microseconds >= 0 &&
                   quantized.first_active_microseconds >= 0 &&
                   std::llabs(smooth.first_active_microseconds -
                              quantized.first_active_microseconds) <=
                       activation_elapsed_budget_microseconds,
               std::to_string(cadence_hertz) +
                   "Hz 同一 position=v*t 的 smooth/固定FOV量化轨迹必须在 Q/v+一个最慢sample 内建立，首次us=" +
                   std::to_string(smooth.first_active_microseconds) + "/" +
                   std::to_string(quantized.first_active_microseconds));
        const Trace stationary = run_case(
            cadence_hertz, Sampling::STATIONARY);
        expect(stationary.track_id != 0 && stationary.stable_track_id &&
                   stationary.first_active_microseconds < 0 &&
                   stationary.active_frames == 0,
               std::to_string(cadence_hertz) +
                   "Hz fresh stationary 不得建立 prediction");

        const StaleTrace stale = run_stale_case(cadence_hertz);
        expect(stale.track_id != 0 && stale.stable_track_id &&
                   stale.pre_hold_displacement_pixels <
                       kPredictionMotionEvidenceDeadzonePixels &&
                   stale.pre_hold_displacement_pixels +
                           kResumeDisplacementPixels >
                       kPredictionMotionEvidenceDeadzonePixels,
               std::to_string(cadence_hertz) +
                   "Hz stale-negative 夹具必须在 deadzone 两侧构造微步");
        expect(stale.hold_microseconds >= kStaleHoldMicroseconds &&
                   stale.active_before_resume == 0 &&
                   !stale.active_at_resume,
               std::to_string(cadence_hertz) +
                   "Hz 80ms 真零后微步不得继承陈旧 evidence 直接建立 prediction，hold us=" +
                   std::to_string(stale.hold_microseconds));
    }
}

void test_prediction_motion_evidence_rewarms_after_track_discontinuity() {
    constexpr int kFrameIntervalMicroseconds = 8000;
    constexpr int kBuildFrames = 220;
    constexpr int kSettleFrames = 8;
    constexpr int kProbeFrames = 140;
    constexpr int kEarlyProbeFrames = 50;
    constexpr int kLateProbeFrames = 20;
    enum class Discontinuity { LOSS, BODY_HEAD_BODY };
    struct Trace {
        bool built = false;
        std::uint64_t track_id_before = 0;
        std::uint64_t track_id_after = 0;
        int early_reactivation_frames = 0;
        int late_reactivation_frames = 0;
    };
    const auto run_case = [&](Discontinuity discontinuity) {
        AimConfig config;
        config.min_confirmed_hits = 1;
        config.max_lost_frames = 3;
        config.deadzone_pixels = 1.5f;
        config.smoothing = 0.475f;
        config.counts_per_pixel_x = 0.40f;
        config.counts_per_pixel_y = 0.40f;
        config.max_counts_per_frame = 12.0f;
        config.acquisition_range_percent = 100.0f;
        config.body_aim_height_ratio = 0.50f;
        config.enable_delay_compensation = false;
        config.enable_prediction = true;
        FixedCameraPredictionAim aim(config);
        const auto base = std::chrono::steady_clock::now() +
            std::chrono::seconds(1);
        Trace trace;
        std::uint64_t sequence = 1;
        const auto process = [&](float source_x, bool empty, bool head_only,
                                 bool settle) {
            const long long elapsed_microseconds =
                static_cast<long long>(sequence - 1) *
                kFrameIntervalMicroseconds;
            AimFrame frame = make_frame(
                sequence++, base +
                    std::chrono::microseconds(elapsed_microseconds));
            frame.control_at = frame.captured_at +
                std::chrono::milliseconds(4);
            frame.control_center_x = settle ? source_x : source_x - 16.0f;
            frame.control_center_y = 160.0f;
            frame.lock_active = true;
            if (!empty) {
                frame.detections = {head_only
                    ? head_box(source_x, 140.0f, 16.0f, 18.0f)
                    : body_box(source_x, 160.0f, 40.0f, 80.0f)};
            }
            return aim.process(frame);
        };

        float source_x = 176.0f;
        for (int index = 0; index < kBuildFrames; ++index) {
            source_x += 2.0f *
                (static_cast<float>(kFrameIntervalMicroseconds) / 1000000.0f);
            const AimResult result = process(source_x, false, false, false);
            expect(result.status == AimStatus::SUCCESS && result.has_target,
                   "S 生命周期夹具建立段必须命中 Aim::process");
            if (!result.has_target) continue;
            trace.track_id_before = result.target.track_id;
            trace.built = trace.built || result.target.lead_active;
        }
        if (discontinuity == Discontinuity::LOSS) {
            const AimResult lost = process(source_x, true, false, true);
            expect(lost.status == AimStatus::SUCCESS,
                   "S 生命周期丢失帧必须走生产 success/empty seam");
        } else {
            for (int index = 0; index < 3; ++index) {
                source_x += 2.0f *
                    (static_cast<float>(kFrameIntervalMicroseconds) /
                     1000000.0f);
                const AimResult head_result =
                    process(source_x, false, true, true);
                expect(head_result.status == AimStatus::SUCCESS &&
                           head_result.has_target,
                       "S 生命周期语义切换必须保持同一生产 Track");
            }
        }
        for (int index = 0; index < kSettleFrames + kProbeFrames; ++index) {
            source_x += 2.0f *
                (static_cast<float>(kFrameIntervalMicroseconds) / 1000000.0f);
            const AimResult result = process(
                source_x, false, false, index < kSettleFrames);
            expect(result.status == AimStatus::SUCCESS && result.has_target,
                   "S 生命周期恢复段必须命中 Aim::process");
            if (!result.has_target) continue;
            trace.track_id_after = result.target.track_id;
            if (index >= kSettleFrames &&
                index < kSettleFrames + kEarlyProbeFrames &&
                result.target.lead_active) {
                ++trace.early_reactivation_frames;
            }
            if (index >= kSettleFrames + kProbeFrames - kLateProbeFrames &&
                result.target.lead_active) {
                ++trace.late_reactivation_frames;
            }
        }
        return trace;
    };
    for (const Discontinuity discontinuity : {
             Discontinuity::LOSS, Discontinuity::BODY_HEAD_BODY}) {
        const Trace trace = run_case(discontinuity);
        const std::string name = discontinuity == Discontinuity::LOSS
            ? "loss" : "body-head-body";
        expect(trace.built,
               name + " reset 夹具必须先建立 prediction");
        expect(trace.track_id_before != 0 &&
                   trace.track_id_before == trace.track_id_after,
               name + " 必须在同一 Track identity 内验证 epoch reset");
        expect(trace.early_reactivation_frames == 0,
               name + " 后不得继承旧 motion evidence 提前重入，实际=" +
                   std::to_string(trace.early_reactivation_frames));
        expect(trace.late_reactivation_frames > 0,
               name + " reset 后达到同一真实位移证据必须最终恢复 prediction，实际=" +
                   std::to_string(trace.late_reactivation_frames));
    }
}

// 无独立Y来源的当前目标必须等于同一公开输入的合法基础对照。
void expect_y_source_base(const AimResult& result, const AimResult& baseline, const AimConfig& config) {
    expect(baseline.status == AimStatus::SUCCESS && result.has_target == baseline.has_target,
           "Y来源基础对照必须处理成功且保持目标存在性");
    if (!result.has_target || !baseline.has_target) return;
    expect(std::isfinite(result.target.lead_y) && std::fabs(result.target.lead_y)<=0.001f &&
               std::isfinite(result.target.aim_y) &&
               std::fabs(result.target.base_aim_y-baseline.target.base_aim_y)<=0.001f &&
               std::fabs(result.target.aim_y-baseline.target.aim_y)<=0.001f &&
               result.target.predicted==baseline.target.predicted &&
               result.command.dy_counts==baseline.command.dy_counts &&
               std::hypot(float(result.command.dx_counts),float(result.command.dy_counts))<=config.max_counts_per_frame+0.001f,
           "无独立Y来源仍须逐帧基础目标/几何一致、无Y提前且命令不越界");
}

void test_horizontal_partial_visibility_preserves_vertical_motion_evidence() {
    constexpr int kFrameIntervalMicroseconds = 8000;
    constexpr int kFrameCount = 280;
    constexpr int kPartialBegin = 220;
    constexpr int kPartialEnd = 223;
    struct Sample {
        bool lead_active = false;
        float lead_y = 0.0f;
        int command_y = 0;
    };
    struct Trace {
        bool built = false;
        int corrective_y_frames = 0;
        std::uint64_t track_id = 0;
        std::vector<Sample> samples;
    };
    const auto run_case = [&](bool partial_enabled) {
        AimConfig config;
        config.min_confirmed_hits = 1;
        config.deadzone_pixels = 1.5f;
        config.smoothing = 0.475f;
        config.counts_per_pixel_x = 0.40f;
        config.counts_per_pixel_y = 0.40f;
        config.max_counts_per_frame = 12.0f;
        config.acquisition_range_percent = 100.0f;
        config.body_aim_height_ratio = 0.50f;
        config.enable_delay_compensation = false;
        config.enable_prediction = true;
        FixedCameraPredictionAim aim(config);
    AimConfig y_basic_config=config;
    y_basic_config.enable_prediction=false;
    FixedCameraPredictionAim y_basic(y_basic_config);
        const auto base = std::chrono::steady_clock::now() +
            std::chrono::seconds(1);
        Trace trace;
        trace.samples.reserve(kFrameCount);
        float source_y = 128.0f;
        const float frame_seconds =
            static_cast<float>(kFrameIntervalMicroseconds) / 1000000.0f;
        for (int index = 0; index < kFrameCount; ++index) {
            source_y += 4.0f * frame_seconds;
            const bool partial = partial_enabled &&
                index >= kPartialBegin && index < kPartialEnd;
            const float width = partial ? 20.0f : 40.0f;
            const float center_x = partial ? 170.0f : 180.0f;
            AimFrame frame = make_frame(
                static_cast<std::uint64_t>(index + 1),
                base + std::chrono::microseconds(
                    static_cast<long long>(index) *
                    kFrameIntervalMicroseconds));
            frame.control_at = frame.captured_at +
                std::chrono::milliseconds(4);
            frame.control_center_x = 180.0f;
            frame.control_center_y = source_y - 20.0f;
            frame.lock_active = true;
            frame.detections = {
                body_box(center_x, source_y, width, 80.0f)};
            const AimResult result = aim.process(frame);
        expect_y_source_base(result,y_basic.process(frame),config);
            expect(result.status == AimStatus::SUCCESS && result.has_target,
                   "X-only partial/Y evidence 回放必须逐帧命中 Aim::process");
            if (!result.has_target) continue;
            if (trace.track_id == 0) trace.track_id = result.target.track_id;
            expect(result.target.track_id == trace.track_id,
                   "X-only partial 不得切换 Y-dominant Track identity");
            if (result.command.dy_counts>0) ++trace.corrective_y_frames;
            if (index < kPartialBegin) {
                trace.built = trace.built ||
                    std::fabs(result.target.lead_y) > 0.001f;
            }
            trace.samples.push_back({
                result.target.lead_active,
                result.target.lead_y,
                result.command.dy_counts});
        }
        return trace;
    };
    const Trace reference = run_case(false);
    const Trace partial = run_case(true);
    int state_mismatches = 0;
    int command_mismatches = 0;
    float maximum_lead_y_delta = 0.0f;
    for (int index = kPartialBegin;
         index < std::min(
             kFrameCount, kPartialEnd + 24); ++index) {
        const Sample& expected = reference.samples[static_cast<std::size_t>(index)];
        const Sample& actual = partial.samples[static_cast<std::size_t>(index)];
        state_mismatches += expected.lead_active != actual.lead_active ? 1 : 0;
        command_mismatches += expected.command_y != actual.command_y ? 1 : 0;
        maximum_lead_y_delta = std::max(
            maximum_lead_y_delta,
            std::fabs(expected.lead_y - actual.lead_y));
    }
    expect(reference.corrective_y_frames>0 && partial.corrective_y_frames>0, "Y当前20px误差仍须存在真实同向纠正请求");
    expect(reference.track_id != 0 && reference.track_id == partial.track_id, "X partial必须保持原Track身份");
    expect_y_timing_history(true, reference.built && partial.built &&
               reference.track_id == partial.track_id,
           "X-only partial 夹具必须先建立同一 Y-dominant prediction");
    expect(state_mismatches == 0 && command_mismatches == 0 &&
               maximum_lead_y_delta <= 0.01f,
           "X-only partial 不得清除独立 Y motion evidence，状态/命令/lead差=" +
               std::to_string(state_mismatches) + "/" +
               std::to_string(command_mismatches) + "/" +
               std::to_string(maximum_lead_y_delta));
}

void test_vertical_prediction_reversal_rewarms_vertical_evidence() {
    constexpr int kFrameIntervalMicroseconds = 8000;
    constexpr int kBuildFrames = 220;
    constexpr int kMaximumSettleFrames = 64;
    constexpr int kMaximumProbeFrames = 140;
    constexpr auto kCenteredRearmTime = std::chrono::milliseconds(50);
    constexpr float kReversePixelsPerSecond = 3.0f;
    constexpr float kMinimumReverseDisplacementPixels =
        static_cast<float>(
            kMaximumSettleFrames + kMaximumProbeFrames) *
        kReversePixelsPerSecond *
        (static_cast<float>(kFrameIntervalMicroseconds) / 1000000.0f);
    static_assert(
        kMinimumReverseDisplacementPixels >
        kPredictionMotionEvidenceDeadzonePixels);
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = kPredictionMotionEvidenceDeadzonePixels;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.40f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 12.0f;
    config.acquisition_range_percent = 100.0f;
    config.body_aim_height_ratio = 0.50f;
    config.enable_delay_compensation = false;
    config.enable_prediction = true;
    FixedCameraPredictionAim aim(config);
    AimConfig y_basic_config=config;
    y_basic_config.enable_prediction=false;
    FixedCameraPredictionAim y_basic(y_basic_config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    std::uint64_t sequence = 1;
    float source_x = 176.0f;
    float source_y = 176.0f;
    bool vertical_lead_built = false;
    int positive_corrections=0;
    int negative_corrections=0;
    std::uint64_t track_id = 0;
    bool previous_lead_active = false;
    bool release_seen = false;
    bool centered_rearm_elapsed = false;
    bool active_before_reverse_evidence = false;
    bool negative_vertical_reactivation_seen = false;
    int pre_deadzone_probe_samples = 0;
    std::chrono::steady_clock::time_point last_captured_at{};
    std::chrono::steady_clock::time_point centered_anchor_at{};
    const auto process = [&](bool settle, float control_center_offset_y) {
        const long long elapsed_microseconds =
            static_cast<long long>(sequence - 1) *
            kFrameIntervalMicroseconds;
        AimFrame frame = make_frame(
            sequence++, base +
                std::chrono::microseconds(elapsed_microseconds));
        last_captured_at = frame.captured_at;
        frame.control_at = frame.captured_at +
            std::chrono::milliseconds(4);
        frame.control_center_x = source_x;
        frame.control_center_y = settle
            ? source_y : source_y + control_center_offset_y;
        frame.lock_active = true;
        frame.detections = {
            body_box(source_x, source_y, 40.0f, 80.0f)};
        const AimResult result=aim.process(frame);
        expect_y_source_base(result,y_basic.process(frame),config);
        return result;
    };
    const float frame_seconds =
        static_cast<float>(kFrameIntervalMicroseconds) / 1000000.0f;
    for (int index = 0; index < kBuildFrames; ++index) {
        source_x += 2.0f * frame_seconds;
        source_y += 3.0f * frame_seconds;
        const AimResult result = process(false, -16.0f);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "Y reverse 建立段必须命中 Aim::process");
        if (!result.has_target) continue;
        track_id = result.target.track_id;
        if (result.command.dy_counts>0) ++positive_corrections;
        vertical_lead_built = vertical_lead_built ||
            std::fabs(result.target.lead_y) > 0.001f;
        previous_lead_active = result.target.lead_active;
    }
    const float reverse_origin_y = source_y;
    for (int index = 0;
         index < kMaximumSettleFrames && !centered_rearm_elapsed;
         ++index) {
        source_x += 2.0f * frame_seconds;
        source_y -= kReversePixelsPerSecond * frame_seconds;
        const AimResult result = process(true, 16.0f);
        expect(result.status == AimStatus::SUCCESS && result.has_target &&
                   result.target.track_id == track_id,
               "Y reverse 必须在同一 Track 的真实反向段验证");
        const float settle_reverse_displacement = reverse_origin_y-source_y;
        if (settle_reverse_displacement <= kPredictionMotionEvidenceDeadzonePixels) {
            ++pre_deadzone_probe_samples;
            active_before_reverse_evidence = active_before_reverse_evidence || std::fabs(result.target.lead_y)>0.001f;
        }
        const bool observed_inactive = result.has_target &&
            !result.target.predicted && !result.target.lead_active;
        if (previous_lead_active && observed_inactive) {
            // release 样本只清状态，不会进入 centered timer；从下一枚
            // 连续合格样本才建立真实时间锚。
            release_seen = true;
            centered_anchor_at = {};
        } else if (release_seen && observed_inactive) {
            if (centered_anchor_at.time_since_epoch().count() == 0) {
                centered_anchor_at = last_captured_at;
            }
            centered_rearm_elapsed =
                last_captured_at - centered_anchor_at >=
                kCenteredRearmTime;
        } else {
            centered_anchor_at = {};
        }
        previous_lead_active = result.has_target &&
            result.target.lead_active;
    }
    expect_y_timing_history(true, release_seen && centered_rearm_elapsed,
           "Y reverse 必须先观察 release 并完成50ms centered 重武装");
    for (int index = 0;
         index < kMaximumProbeFrames &&
             !negative_vertical_reactivation_seen;
         ++index) {
        source_x += 2.0f * frame_seconds;
        source_y -= kReversePixelsPerSecond * frame_seconds;
        const AimResult result = process(false, 16.0f);
        expect(result.status == AimStatus::SUCCESS && result.has_target &&
                   result.target.track_id == track_id,
               "Y reverse probe 必须保持同一真实观测 Track");
        if (result.command.dy_counts<0) ++negative_corrections;
        const float reverse_displacement = reverse_origin_y - source_y;
        if (reverse_displacement <=
                kPredictionMotionEvidenceDeadzonePixels) {
            ++pre_deadzone_probe_samples;
            if (result.has_target &&
                std::fabs(result.target.lead_y) > 0.001f) {
                active_before_reverse_evidence = true;
            }
        }
        negative_vertical_reactivation_seen = result.has_target &&
            result.target.lead_y < -0.001f;
    }
    expect(positive_corrections>0 && negative_corrections>0, "Y正反当前误差均须保留基础纠正请求");
    expect_y_timing_history(true, vertical_lead_built,
           "Y reverse 夹具必须先通过公开 lead_y 建立纵向 prediction");
    expect(pre_deadzone_probe_samples > 0 &&
               !active_before_reverse_evidence,
           "Y 反向后不得在累计超过 deadzone 前复用旧 motion evidence");
    expect_y_timing_history(true, negative_vertical_reactivation_seen,
           "Y 反向累计超过 deadzone 后必须最终重暖负向 lead_y");
}

void test_prediction_dominant_axis_is_invariant_to_anisotropic_roi_scale() {
    constexpr int kFrameCount = 480;
    constexpr int kFrameIntervalMicroseconds = 8000;
    struct Sample {
        bool lead_active = false;
        bool has_command = false;
        float final_source_x = 0.0f;
        float final_source_y = 0.0f;
        float lead_source_x = 0.0f;
        float lead_source_y = 0.0f;
        int command_x = 0;
        int command_y = 0;
    };
    struct Trace {
        std::uint64_t track_id = 0;
        long long first_active_microseconds = -1;
        std::vector<Sample> samples;
    };
    const auto run_case = [&](int vertical_scale) {
        AimConfig config;
        config.min_confirmed_hits = 1;
        config.deadzone_pixels = 1.5f;
        config.smoothing = 0.475f;
        config.counts_per_pixel_x = 0.40f;
        config.counts_per_pixel_y = 0.40f;
        config.max_counts_per_frame = 12.0f;
        config.acquisition_range_percent = 100.0f;
        config.body_aim_height_ratio = 0.50f;
        config.max_prediction_lead_percent = 1.0f;
        config.enable_delay_compensation = false;
        config.enable_prediction = true;
        FixedCameraPredictionAim aim(config);
    AimConfig y_basic_config=config;
    y_basic_config.enable_prediction=false;
    FixedCameraPredictionAim y_basic(y_basic_config);
        const auto base = std::chrono::steady_clock::now() +
            std::chrono::seconds(1);
        Trace trace;
        trace.samples.reserve(kFrameCount);
        const float frame_seconds =
            static_cast<float>(kFrameIntervalMicroseconds) / 1000000.0f;
        for (int index = 0; index < kFrameCount; ++index) {
            const float elapsed_seconds =
                static_cast<float>(index) * frame_seconds;
            const int y_phase = index % 40;
            const float y_source_offset =
                static_cast<float>(y_phase <= 20 ? y_phase : 40 - y_phase) *
                7.0f * frame_seconds;
            const float source_x = 208.0f + 10.0f * elapsed_seconds;
            const float source_y = 160.0f + y_source_offset;
            const float y_scale = static_cast<float>(vertical_scale);
            AimFrame frame = make_frame(
                static_cast<std::uint64_t>(index + 1),
                base + std::chrono::microseconds(
                    static_cast<long long>(index) *
                    kFrameIntervalMicroseconds));
            frame.control_at = frame.captured_at +
                std::chrono::milliseconds(100);
            frame.roi_height = 320 * vertical_scale;
            frame.control_center_x = source_x - 32.0f;
            frame.control_center_y = (source_y - 24.0f) * y_scale;
            frame.source_pixels_per_roi_pixel_y = 1.0f / y_scale;
            frame.lock_active = true;
            frame.detections = {body_box(
                source_x, source_y * y_scale,
                40.0f, 80.0f * y_scale)};
            const AimResult result = aim.process(frame);
        expect_y_source_base(result,y_basic.process(frame),config);
            expect(result.status == AimStatus::SUCCESS && result.has_target,
                   "非等比 ROI MR-S 必须逐帧命中 Aim::process");
            if (!result.has_target) continue;
            trace.track_id = result.target.track_id;
            trace.samples.push_back({
                result.target.lead_active,
                result.has_command,
                result.target.prediction_aim_x *
                    frame.source_pixels_per_roi_pixel_x,
                result.target.prediction_aim_y *
                    frame.source_pixels_per_roi_pixel_y,
                result.target.lead_x * frame.source_pixels_per_roi_pixel_x,
                result.target.lead_y * frame.source_pixels_per_roi_pixel_y,
                result.command.dx_counts,
                result.command.dy_counts});
            if (result.target.lead_active &&
                trace.first_active_microseconds < 0) {
                trace.first_active_microseconds =
                    static_cast<long long>(index) *
                    kFrameIntervalMicroseconds;
            }
        }
        return trace;
    };
    const Trace source = run_case(1);
    const Trace stretched_y = run_case(2);
    int state_mismatches = 0;
    int command_mismatches = 0;
    float maximum_final_source_delta = 0.0f;
    float maximum_lead_source_delta = 0.0f;
    for (std::size_t index = 0;
         index < std::min(source.samples.size(),
                          stretched_y.samples.size()); ++index) {
        const Sample& expected = source.samples[index];
        const Sample& actual = stretched_y.samples[index];
        state_mismatches += expected.lead_active != actual.lead_active ? 1 : 0;
        command_mismatches +=
            expected.has_command != actual.has_command ||
                expected.command_x != actual.command_x ||
                expected.command_y != actual.command_y ? 1 : 0;
        maximum_final_source_delta = std::max(
            maximum_final_source_delta,
            std::hypot(
                expected.final_source_x - actual.final_source_x,
                expected.final_source_y - actual.final_source_y));
        maximum_lead_source_delta = std::max(
            maximum_lead_source_delta,
            std::hypot(
                expected.lead_source_x - actual.lead_source_x,
                expected.lead_source_y - actual.lead_source_y));
    }
    expect(source.track_id != 0 && source.track_id == stretched_y.track_id &&
               source.first_active_microseconds >= 0 &&
               stretched_y.first_active_microseconds >= 0 &&
               std::llabs(source.first_active_microseconds -
                          stretched_y.first_active_microseconds) <=
                   kFrameIntervalMicroseconds &&
               state_mismatches == 0 && command_mismatches == 0 &&
               maximum_final_source_delta <= 0.05f &&
               maximum_lead_source_delta <= 0.05f,
           "同一二维源轨迹不得因 Y-only ROI 表示缩放改变状态/final/lead/命令，首次=" +
               std::to_string(source.first_active_microseconds) + "/" +
               std::to_string(stretched_y.first_active_microseconds) +
               "，状态/命令差=" + std::to_string(state_mismatches) + "/" +
               std::to_string(command_mismatches) +
               "，final/lead source最大差=" +
               std::to_string(maximum_final_source_delta) + "/" +
               std::to_string(maximum_lead_source_delta));
}

void test_prediction_direct_feedforward_has_no_absolute_velocity_mode() {
    constexpr float kFrameSeconds = 1.0f / 120.0f;
    constexpr float kBuildMotionPerFrame = 2.50f;
    constexpr float kMeasuredMotionPerFrame = 1.25f;
    constexpr int kBuildFrames = 360;
    constexpr int kActuationDelayFrames = 2;
    constexpr int kFrameCount = 960;
    constexpr int kMeasureFrames = 240;
    // 0.5 count 是整数执行的一半量化步，只约束同一连续轨迹的单帧输出
    // 跳变；它不是人物速度判据，也不得进入生产控制分支。
    constexpr float kMaximumFeedforwardStepCounts = 0.50f;
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.80f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 12.0f;
    config.acquisition_range_percent = 100.0f;
    config.body_aim_height_ratio = 0.50f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 16.0f;
    config.max_delay_compensation_ms = 16.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = true;
    config.prediction_establishment_ms = 150.0f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    std::array<int, kActuationDelayFrames> delayed_commands{};
    float world_target_x = 0.0f;
    float camera_x = 0.0f;    FixtureBackground fixture_background;
    float previous_feedforward = 0.0f;
    float previous_lead_x = 0.0f;
    bool previous_active_sample = false;
    int valid_frames = 0;
    int lead_active_frames = 0;
    int discontinuous_feedforward_steps = 0;
    float maximum_feedforward_step = 0.0f;
    float maximum_lead_step = 0.0f;
    float maximum_base_error = 0.0f;

    for (int index = 0; index < kFrameCount; ++index) {
        const int slot = index % kActuationDelayFrames;
        camera_x += delayed_commands[slot] /
            config.counts_per_pixel_x;
        delayed_commands[slot] = 0;
        world_target_x += index < kBuildFrames
            ? kBuildMotionPerFrame : kMeasuredMotionPerFrame;
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(
                static_cast<long long>(
                    index * kFrameSeconds * 1000000.0f)));
        frame.control_at = frame.captured_at +
            std::chrono::milliseconds(1);
        frame.lock_active = true;
        frame.detections = {body_box(
            160.0f + world_target_x - camera_x,
            160.0f, 40.0f, 80.0f)};
        fixture_background.observe(frame, camera_x);        const AimResult result = aim.process(frame);
        if (result.status != AimStatus::SUCCESS || !result.has_target) {
            previous_active_sample = false;
            continue;
        }
        if (result.has_command) {
            delayed_commands[slot] = result.command.dx_counts;
        }
        if (index < kFrameCount - kMeasureFrames) continue;
        ++valid_frames;
        maximum_base_error = std::max(
            maximum_base_error,
            std::fabs(result.target.base_aim_x -
                      frame.control_center_x));
        if (!result.target.lead_active) {
            previous_active_sample = false;
            continue;
        }
        ++lead_active_frames;
        if (previous_active_sample) {
            const float feedforward_step = std::fabs(
                result.control.feedforward_x_counts -
                previous_feedforward);
            const float lead_step = std::fabs(
                result.target.lead_x - previous_lead_x);
            maximum_feedforward_step = std::max(
                maximum_feedforward_step, feedforward_step);
            maximum_lead_step = std::max(
                maximum_lead_step, lead_step);
            if (feedforward_step > kMaximumFeedforwardStepCounts) {
                ++discontinuous_feedforward_steps;
            }
        }
        previous_feedforward = result.control.feedforward_x_counts;
        previous_lead_x = result.target.lead_x;
        previous_active_sample = true;
    }

    expect(valid_frames == kMeasureFrames &&
               lead_active_frames == kMeasureFrames &&
               maximum_base_error < 20.0f,
           "低 cadence X deletion fixture 必须保持同一目标、连续 lead 和框内基础控制，"
           "有效/活动=" + std::to_string(valid_frames) + "/" +
               std::to_string(lead_active_frames) + "，基础误差=" +
               std::to_string(maximum_base_error));
    expect(discontinuous_feedforward_steps == 0 &&
               maximum_feedforward_step <=
                   kMaximumFeedforwardStepCounts,
           "同一连续轨迹的 X direct feedforward 不得因旧绝对 counts/s 分类"
           "反复切换公式，超半量化步帧=" +
               std::to_string(discontinuous_feedforward_steps) +
               "，最大前馈步长=" +
               std::to_string(maximum_feedforward_step) +
               "，同期最大 lead 步长=" +
               std::to_string(maximum_lead_step));
}

void test_prediction_confirmed_stop_has_no_absolute_velocity_mode() {
    constexpr float kFrameSeconds = 1.0f / 120.0f;
    constexpr int kActuationDelayFrames = 2;
    constexpr int kBuildFrames = 360;
    constexpr int kMovingFrames = 480;
    constexpr int kFrameCount = 500;
    struct Sample {
        int valid_frames = 0;
        int moving_lead_frames = 0;
        int moving_maintenance_frames = 0;
        int release_frames = 0;
        float stop_peak = 0.0f;
    };
    const auto run_case = [&](float build_motion_per_frame,
                              float counts_per_pixel_x) {
        AimConfig config;
        config.min_confirmed_hits = 1;
        config.deadzone_pixels = 1.5f;
        config.smoothing = 0.475f;
        config.counts_per_pixel_x = counts_per_pixel_x;
        config.counts_per_pixel_y = 0.40f;
        config.max_counts_per_frame = 12.0f;
        config.acquisition_range_percent = 100.0f;
        config.body_aim_height_ratio = 0.50f;
        config.enable_delay_compensation = true;
        config.control_delay_ms = 16.0f;
        config.max_delay_compensation_ms = 16.0f;
        config.max_delay_compensation_percent = 15.0f;
        config.enable_prediction = true;
        Aim aim(config);
        const auto base = std::chrono::steady_clock::now() +
            std::chrono::seconds(1);
        std::array<int, kActuationDelayFrames> delayed_commands{};
        float world_target_x = 0.0f;
        float camera_x = 0.0f;
        FixtureBackground fixture_background;
        Sample sample;

        for (int index = 0; index < kFrameCount; ++index) {
            const int slot = index % kActuationDelayFrames;
            camera_x += delayed_commands[slot] /
                config.counts_per_pixel_x;
            delayed_commands[slot] = 0;
            if (index < kBuildFrames) {
                world_target_x += build_motion_per_frame;
            } else if (index < kMovingFrames) {
                world_target_x += 4.0f;
            }
            AimFrame frame = make_frame(
                static_cast<std::uint64_t>(index + 1),
                base + std::chrono::microseconds(
                    static_cast<long long>(
                        index * kFrameSeconds * 1000000.0f)));
            frame.control_at = frame.captured_at +
                std::chrono::milliseconds(1);
            frame.lock_active = true;
            frame.detections = {body_box(
                160.0f + world_target_x - camera_x,
                160.0f, 40.0f, 80.0f)};
            fixture_background.observe(frame, camera_x);
            const AimResult result = aim.process(frame);
            if (result.status != AimStatus::SUCCESS ||
                !result.has_target) {
                continue;
            }
            ++sample.valid_frames;
            if (result.has_command) {
                delayed_commands[slot] = result.command.dx_counts;
            }
            expect(index == 0 || result.control.background_motion_use_x == AimBackgroundMotionUse::CONSUMED,
                   "原停止轨迹的相邻源帧对必须消费独立背景");
            expect(std::isfinite(result.target.aim_x) && std::isfinite(result.control.shaped_x_counts) &&
                       std::hypot(static_cast<float>(result.command.dx_counts),
                                  static_cast<float>(result.command.dy_counts)) <= config.max_counts_per_frame,
                   "停止来源合同必须保留有限输出与原二维上限");
            if (index >= kBuildFrames && index < kMovingFrames) {
                if (result.target.lead_active && result.target.lead_x > 0.0f) ++sample.moving_lead_frames;
                if (result.control.target_motion_maintenance_x_counts > 0.0f) ++sample.moving_maintenance_frames;
            }
            if (index >= kMovingFrames) {
                sample.stop_peak = std::max(sample.stop_peak, std::fabs(result.target.base_aim_x - 160.0f));
            }
            if (index >= kMovingFrames + 13) {
                ++sample.release_frames;
                expect(std::fabs(result.target.lead_x) <= 0.001f &&
                           std::fabs(result.target.aim_x - result.target.base_aim_x) <= 0.001f &&
                           std::fabs(result.control.target_motion_maintenance_x_counts) <= 0.50f,
                       "有效零世界运动后必须释放预测与维护，位置残差仍可继续纠偏");
            }

        }
        return sample;
    };

    const Sample above_old_threshold = run_case(4.90f, 0.845f);
    const Sample below_old_threshold = run_case(5.10f, 0.805f);
    const auto verify = [&](const Sample& sample) {
        expect(sample.valid_frames == kFrameCount &&
                   sample.moving_lead_frames == kMovingFrames - kBuildFrames &&
                   sample.moving_maintenance_frames == kMovingFrames - kBuildFrames &&
                   sample.release_frames == kFrameCount - (kMovingFrames + 13),
               "旧速度分类两侧均须完整消费移动来源，并在停止确认后释放预测与维护");
        std::cout << "confirmed-stop 未改变的完整停车峰=" << sample.stop_peak << '\n';
    };
    verify(above_old_threshold);
    verify(below_old_threshold);
}

void test_prediction_stop_measurement_has_no_absolute_velocity_mode() {
    constexpr float kFrameSeconds = 1.0f / 120.0f;
    constexpr int kActuationDelayFrames = 2;
    constexpr int kBuildFrames = 360;
    constexpr int kMovingFrames = 480;
    constexpr int kEvidenceFrame = kMovingFrames + 19;
    constexpr int kFrameCount = 520;
    constexpr float kCountsPerPixelX = 0.81f;
    constexpr float kCameraResponse = 1.10f;
    const auto make_config = [&] {
        AimConfig config;
        config.min_confirmed_hits = 1;
        config.deadzone_pixels = 1.5f;
        config.smoothing = 0.475f;
        config.counts_per_pixel_x = kCountsPerPixelX;
        config.counts_per_pixel_y = 0.40f;
        config.max_counts_per_frame = 12.0f;
        config.acquisition_range_percent = 100.0f;
        config.body_aim_height_ratio = 0.50f;
        config.enable_delay_compensation = true;
        config.control_delay_ms = 16.0f;
        config.max_delay_compensation_ms = 16.0f;
        config.max_delay_compensation_percent = 15.0f;
        config.enable_prediction = true;
        return config;
    };
    struct MotionSample {
        int valid_frames = 0;
        int moving_lead_frames = 0;
        int moving_maintenance_frames = 0;
        int release_frames = 0;
        int fresh_step_frames = 0;
        float stop_peak = 0.0f;
    };
    const auto run_moving_case = [&] {
        AimConfig config = make_config();
        Aim aim(config);
        const auto base = std::chrono::steady_clock::now() +
            std::chrono::seconds(1);
        std::array<int, kActuationDelayFrames> delayed_commands{};
        float world_target_x = 2.5f;
        float camera_x = 0.0f;
        FixtureBackground fixture_background;
        MotionSample sample;
        for (int index = 0; index < kFrameCount; ++index) {
            const int slot = index % kActuationDelayFrames;
            camera_x += delayed_commands[slot] /
                config.counts_per_pixel_x * kCameraResponse;
            delayed_commands[slot] = 0;
            if (index < kBuildFrames) {
                world_target_x += 2.5f;
            } else if (index < kMovingFrames) {
                world_target_x += 1.25f;
            }
            if (index == kEvidenceFrame) {
                // 停稳后的同向 1.65 px 小位移只提供一次新的屏幕运动证据，
                // 不改变 120 Hz、两帧反馈、控制参数或物理上限。
                world_target_x += 1.65f;
            }
            AimFrame frame = make_frame(
                static_cast<std::uint64_t>(index + 1),
                base + std::chrono::microseconds(static_cast<long long>(
                    index * kFrameSeconds * 1000000.0f)));
            frame.control_at = frame.captured_at + std::chrono::milliseconds(1);
            frame.lock_active = true;
            frame.detections = {body_box(
                160.0f + world_target_x - camera_x,
                160.0f, 40.0f, 80.0f)};
            fixture_background.observe(frame, camera_x);
            const AimResult result = aim.process(frame);
            if (result.status != AimStatus::SUCCESS || !result.has_target) {
                continue;
            }
            ++sample.valid_frames;
            if (result.has_command) {
                delayed_commands[slot] = result.command.dx_counts;
            }
            expect(index == 0 || result.control.background_motion_use_x == AimBackgroundMotionUse::CONSUMED,
                   "原停止轨迹的相邻源帧对必须消费独立背景");
            expect(std::isfinite(result.target.aim_x) && std::isfinite(result.control.shaped_x_counts) &&
                       std::hypot(static_cast<float>(result.command.dx_counts),
                                  static_cast<float>(result.command.dy_counts)) <= config.max_counts_per_frame,
                   "停止来源合同必须保留有限输出与原二维上限");
            if (index >= kBuildFrames && index < kMovingFrames) {
                if (result.target.lead_active && result.target.lead_x > 0.0f) ++sample.moving_lead_frames;
                if (result.control.target_motion_maintenance_x_counts > 0.0f) ++sample.moving_maintenance_frames;
            }
            if (index >= kMovingFrames) {
                sample.stop_peak = std::max(sample.stop_peak, std::fabs(result.target.base_aim_x - 160.0f));
            }
            if ((index >= kMovingFrames + 13 && index < kEvidenceFrame) ||
                index >= kEvidenceFrame + 13) {
                ++sample.release_frames;
                expect(std::fabs(result.target.lead_x) <= 0.001f &&
                           std::fabs(result.target.aim_x - result.target.base_aim_x) <= 0.001f &&
                           std::fabs(result.control.target_motion_maintenance_x_counts) <= 0.50f,
                       "有效零世界运动后必须释放预测与维护，位置残差仍可继续纠偏");
            }
            if (index == kEvidenceFrame) {
                ++sample.fresh_step_frames;
                const float world_left = result.control.reverse_translation_raw_left_x_roi_pixels -
                    frame.background_motion_x.dx_roi_pixels;
                const float world_right = result.control.reverse_translation_raw_right_x_roi_pixels -
                    frame.background_motion_x.dx_roi_pixels;
                expect(std::fabs(world_left - 1.65f) <= 0.001f &&
                           std::fabs(world_right - 1.65f) <= 0.001f &&
                           result.control.observer_target_velocity_x_counts_per_second > 0.0f &&
                           result.control.target_motion_maintenance_x_counts > 0.0f,
                       "原单次源位移必须进入同向维护，不要求单样本建立持续预测");
            }

        }
        return sample;
    };

    const MotionSample moving = run_moving_case();
    expect(moving.valid_frames == kFrameCount &&
               moving.moving_lead_frames == kMovingFrames - kBuildFrames &&
               moving.moving_maintenance_frames == kMovingFrames - kBuildFrames &&
               moving.release_frames == 14 && moving.fresh_step_frames == 1,
           "原测量轨迹须非空建立运动预测，单次新位移被消费后再释放");
    std::cout << "stop-measurement 未改变的完整停车峰=" << moving.stop_peak << '\n';

    AimConfig static_config = make_config();
    Aim static_aim(static_config);
    const auto static_base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    std::array<int, kActuationDelayFrames> static_delayed_commands{};
    constexpr float kStaticWorldTargetX = 2.5f;
    float static_camera_x = 0.0f;    FixtureBackground static_fixture_background;
    int static_command_frames = 0;
    int static_prediction_frames = 0;
    float maximum_static_lead = 0.0f;
    for (int index = 0; index < kFrameCount; ++index) {
        const int slot = index % kActuationDelayFrames;
        static_camera_x += static_delayed_commands[slot] /
            static_config.counts_per_pixel_x * kCameraResponse;
        static_delayed_commands[slot] = 0;
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            static_base + std::chrono::microseconds(static_cast<long long>(
                index * kFrameSeconds * 1000000.0f)));
        frame.control_at = frame.captured_at + std::chrono::milliseconds(1);
        frame.lock_active = true;
        frame.detections = {body_box(
            160.0f + kStaticWorldTargetX - static_camera_x,
            160.0f, 40.0f, 80.0f)};
        static_fixture_background.observe(frame, static_camera_x);        const AimResult result = static_aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "同 cadence 静态相机反馈负例必须逐帧保留合法目标");
        if (!result.has_target) continue;
        const float lead = std::fabs(result.target.lead_x);
        maximum_static_lead = std::max(maximum_static_lead, lead);
        if (result.target.lead_active && lead > 0.25f) {
            ++static_prediction_frames;
        }
        if (result.has_command) {
            ++static_command_frames;
            static_delayed_commands[slot] = result.command.dx_counts;
        }
    }
    expect(static_command_frames > 0 && static_prediction_frames == 0 &&
               maximum_static_lead <= 0.25f,
           "删除测量源速度资格后，120 Hz 两帧静态相机反馈仍不得建立 X prediction，"
           "命令帧=" + std::to_string(static_command_frames) +
               "，prediction 帧=" + std::to_string(static_prediction_frames) +
               "，最大 lead=" + std::to_string(maximum_static_lead));
}

void test_tracking_public_point_is_independent_of_command_age() {
    const auto project_after = [](int age_microseconds) {
        AimConfig config;
        config.min_confirmed_hits = 1;
        config.deadzone_pixels = 0.0f;
        config.smoothing = 1.0f;
        config.counts_per_pixel_x = 1.0f;
        config.counts_per_pixel_y = 1.0f;
        config.max_counts_per_frame = 100.0f;
        config.acquisition_range_percent = 150.0f;
        config.enable_delay_compensation = true;
        config.control_delay_ms = 15.0f;
        config.max_delay_compensation_ms = 44.0f;
        config.max_delay_compensation_percent = 50.0f;
        Aim aim(config);
        const auto base = std::chrono::steady_clock::now() +
            std::chrono::seconds(1);
        AimFrame first = make_frame(1, base);
        first.lock_active = true;
        first.detections = {body(180.0f, 172.0f)};
        const AimResult issued = aim.process(first);
        AimFrame second = make_frame(
            2, base + std::chrono::microseconds(age_microseconds));
        second.lock_active = true;
        second.detections = {body(180.0f, 172.0f)};
        const AimResult projected = aim.process(second);
        return std::pair{issued, projected};
    };

    const auto [young_issued, young] = project_after(4000);
    const auto [before_issued, before] = project_after(14900);
    const auto [after_issued, after] = project_after(15100);
    const auto [expired_issued, expired] = project_after(30000);
    expect(young_issued.has_command &&
               young_issued.command.dx_counts != 0 && young.has_target &&
               before_issued.has_command &&
               before_issued.command.dx_counts != 0 && before.has_target &&
               after_issued.has_command &&
               after_issued.command.dx_counts != 0 && after.has_target &&
               expired_issued.has_command &&
               expired_issued.command.dx_counts != 0 && expired.has_target,
           "命令年龄回归必须生成非零首帧命令和有效次帧目标；"
           "4/14.9 ms 样本才真实含有在途库存");
    expect(young_issued.command.dx_counts ==
                   before_issued.command.dx_counts &&
               before_issued.command.dx_counts ==
                   after_issued.command.dx_counts &&
               before_issued.command.dx_counts ==
                   expired_issued.command.dx_counts,
           "命令年龄回归必须从相同首帧整数命令开始");
    const auto is_base_only = [](const AimResult& result) {
        return result.has_target &&
            !result.target.delay_compensation_active &&
            std::fabs(result.target.delay_compensation_x) < 0.001f &&
            std::fabs(result.target.delay_compensation_y) < 0.001f &&
            std::fabs(result.target.aim_x - result.target.base_aim_x) <
                0.001f &&
            std::fabs(result.target.aim_y - result.target.base_aim_y) <
                0.001f;
    };
    expect(is_base_only(young) && is_base_only(before) &&
               is_base_only(after) && is_base_only(expired),
           "tracking 公有瞄点必须与命令年龄解耦；4/14.9/15.1/30 ms"
           " 均不得重新引入闭环命令响应投影，实际投影=" +
               std::to_string(young.target.delay_compensation_x) + "/" +
               std::to_string(before.target.delay_compensation_x) + "/" +
               std::to_string(after.target.delay_compensation_x) + "/" +
               std::to_string(expired.target.delay_compensation_x));
}

void test_pending_command_age_uses_control_execution_time() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.smoothing = 1.0f;
    config.counts_per_pixel_x = 1.0f;
    config.counts_per_pixel_y = 1.0f;
    config.max_counts_per_frame = 100.0f;
    config.acquisition_range_percent = 150.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 50.0f;
    config.enable_prediction = true;
    Aim aim(config);
    const auto base =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);

    AimFrame first = make_frame(1, base);
    first.control_at = base + std::chrono::milliseconds(10);
    first.lock_active = true;
    first.detections = {body(180.0f, 172.0f)};
    const AimResult issued = aim.process(first);

    // 相对截图已经过去 20 ms，但相对实际控制执行仅过去 10 ms；首条命令
    // 仍应属于 15 ms 在途窗。若错误使用 captured_at，库存会被提前清除。
    AimFrame second = make_frame(
        2, base + std::chrono::milliseconds(14));
    second.control_at = base + std::chrono::milliseconds(20);
    second.lock_active = true;
    second.detections = {body(180.0f, 172.0f)};
    const AimResult pending = aim.process(second);
    const float response = issued.command.dx_counts != 0
        ? -pending.target.delay_compensation_x /
            static_cast<float>(issued.command.dx_counts)
        : 0.0f;
    std::cout << "HISTORICAL inventory_projection15=" << (std::fabs(response - 0.15f) < 0.001f) << '\n';
    expect_public_base_forecast(pending, config.max_counts_per_frame);
    expect(issued.has_command && issued.command.dx_counts != 0 &&
               pending.has_target &&
               pending.control.pending_net_x_counts > 0.0f &&
               std::fabs(pending.control.pending_net_x_counts -
                         issued.command.dx_counts) <= 0.001f,
           "命令库存年龄必须从控制执行时刻计算，不能从截图时刻提前到期，"
           "当前净库存=" +
               std::to_string(pending.control.pending_net_x_counts));
}


void test_tracking_pi_filters_axes_independently() {
    const auto run_case = [](float roi_scale) {
        AimConfig config;
        config.min_confirmed_hits = 1;
        config.deadzone_pixels = 0.0f;
        config.smoothing = 1.0f;
        config.counts_per_pixel_x = 1.0f;
        config.counts_per_pixel_y = 1.0f;
        config.max_counts_per_frame = 100.0f;
        config.acquisition_range_percent = 150.0f;
        config.body_aim_height_ratio = 0.50f;
        config.enable_prediction = false;
        config.enable_delay_compensation = true;
        config.control_delay_ms = 15.0f;
        config.max_delay_compensation_ms = 44.0f;
        config.max_delay_compensation_percent = 50.0f;
        Aim combined(config);
        Aim horizontal_only(config);
        const auto base =
            std::chrono::steady_clock::now() + std::chrono::seconds(1);
        const float roi_width = 320.0f * roi_scale;
        const auto make_case_frame = [&](int index, float center_x,
                                         float control_center_y) {
            AimFrame frame = make_frame(
                static_cast<std::uint64_t>(index + 1),
                base + std::chrono::microseconds(
                    static_cast<long long>(index) * 4167));
            // 同一源画面仅改变 ROI 表示；主机源像素误差与反馈比例保持不变。
            frame.source_pixels_per_roi_pixel_x = 1.0f / roi_scale;
            frame.source_pixels_per_roi_pixel_y = 1.0f / roi_scale;
            frame.roi_width = static_cast<int>(roi_width);
            frame.roi_height = static_cast<int>(roi_width);
            frame.control_at = frame.captured_at +
                std::chrono::milliseconds(1);
            frame.control_center_x = roi_width * 0.50f;
            frame.control_center_y = control_center_y;
            frame.lock_active = true;
            frame.detections = {body_box(
                center_x,
                roi_width * 0.45f,
                roi_width * 0.125f,
                roi_width * 0.25f)};
            return frame;
        };

        const auto combined_frame = [&](int index, float center_x) {
            return make_case_frame(
                index, center_x, roi_width * 0.50f);
        };
        const auto horizontal_frame = [&](int index, float center_x) {
            return make_case_frame(
                index, center_x, roi_width * 0.45f);
        };
        const AimResult vertical = combined.process(combined_frame(
            0, roi_width * 0.50f));
        horizontal_only.process(horizontal_frame(
            0, roi_width * 0.50f));
        const AimResult rotated = combined.process(combined_frame(
            1, roi_width * 0.55f));
        const AimResult horizontal_rotated = horizontal_only.process(
            horizontal_frame(1, roi_width * 0.55f));
        const AimResult growing = combined.process(combined_frame(
            2, roi_width * 0.55f));
        const AimResult horizontal_growing = horizontal_only.process(
            horizontal_frame(2, roi_width * 0.55f));
        expect(vertical.status == AimStatus::SUCCESS &&
                   vertical.has_command &&
                   vertical.command.dx_counts == 0 &&
                   vertical.command.dy_counts < 0,
               "二维方向整形回归必须先建立纯 Y 命令");
        expect(rotated.status == AimStatus::SUCCESS &&
                   rotated.has_command &&
                   rotated.command.dx_counts > 0 &&
                   rotated.command.dy_counts < 0 &&
                   rotated.control.evaluated &&
                   !rotated.control.post_alignment_growth_limited_x &&
                   horizontal_rotated.has_command &&
                   rotated.command.dx_counts ==
                       horizontal_rotated.command.dx_counts &&
                   std::fabs(rotated.control.filtered_x_counts -
                       horizontal_rotated.control.filtered_x_counts) <
                       0.001f &&
                   growing.status == AimStatus::SUCCESS &&
                   growing.has_command &&
                   growing.command.dx_counts > 0 &&
                   growing.command.dy_counts < 0 &&
                   horizontal_growing.has_command &&
                   growing.command.dx_counts ==
                       horizontal_growing.command.dx_counts &&
                   std::fabs(growing.control.filtered_x_counts -
                       horizontal_growing.control.filtered_x_counts) <
                       0.001f,
               "追踪 PI 的 X 滤波必须与既有 Y 误差解耦；加入 Y 误差不得"
               "改变相同 X 图像特征产生的 X 命令，ROI/命令=" +
                   std::to_string(roi_width) + "/(" +
                   std::to_string(vertical.command.dx_counts) + "," +
                   std::to_string(vertical.command.dy_counts) + ")->(" +
                   std::to_string(rotated.command.dx_counts) + "," +
                   std::to_string(rotated.command.dy_counts) + ")->(" +
                   std::to_string(growing.command.dx_counts) + "," +
                   std::to_string(growing.command.dy_counts) + ")");
        return std::pair<int, int>{
            rotated.command.dx_counts, growing.command.dx_counts};
    };

    const auto normal = run_case(1.0f);
    const auto doubled = run_case(2.0f);
    expect(doubled.first == normal.first &&
               doubled.second == normal.second,
           "同一源画面重采样的双轴独立控制必须保持 320/640 ROI 命令相同，320/640=" +
               std::to_string(normal.first) + "," +
               std::to_string(normal.second) + "/" +
               std::to_string(doubled.first) + "," +
               std::to_string(doubled.second));
}


void test_prediction_uses_world_motion_without_inventory_projection() {
    constexpr float kFrameSeconds = 1.0f / 240.0f;
    constexpr int kActuationDelayFrames = 4;
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.40f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 12.0f;
    config.acquisition_range_percent = 100.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 16.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = true;
    config.prediction_establishment_ms = 150.0f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    std::array<int, kActuationDelayFrames> delayed_commands{};
    float world_target_x = -24.0f;
    float camera_x = 0.0f;    FixtureBackground fixture_background;
    int backward_delay_frames = 0;
    int wrong_prediction_direction_frames = 0;
    int prediction_not_ahead_of_base_frames = 0;
    int all_wrong_prediction_direction_frames = 0;
    int lead_active_frames = 0;
    int shifted_base_frames = 0;
    float maximum_lead_distance = 0.0f;
    std::string first_not_ahead_trace;

    for (int index = 0; index < 960; ++index) {
        camera_x += delayed_commands[index % kActuationDelayFrames] /
            config.counts_per_pixel_x * 0.20f;
        delayed_commands[index % kActuationDelayFrames] = 0;
        const float target_velocity = (index / 120) % 2 == 0
            ? -480.0f : -180.0f;
        world_target_x += target_velocity * kFrameSeconds;
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(
                static_cast<long long>(index * 1000000.0f / 240.0f)));
        frame.control_at = frame.captured_at + std::chrono::milliseconds(1);
        frame.lock_active = true;
        frame.detections = {
            body(160.0f + world_target_x - camera_x, 160.0f)};
        fixture_background.observe(frame, camera_x);        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "左移世界方向预测回归必须每帧保留合法目标");
        if (!result.has_target) continue;
        expect_public_base_forecast(result, config.max_counts_per_frame);
        const float box_width = result.target.x2 - result.target.x1;
        const float base_ratio = box_width > 0.0f
            ? (result.target.base_aim_x - result.target.x1) / box_width
            : 0.5f;
        if (std::fabs(base_ratio - 0.5f) > 0.05f) {
            ++shifted_base_frames;
        }
        if (result.target.lead_active &&
            std::fabs(result.target.lead_x) > 0.0f) {
            ++lead_active_frames;
            maximum_lead_distance = std::max(
                maximum_lead_distance,
                std::hypot(result.target.lead_x, result.target.lead_y));
            if (result.target.lead_x >= 0.0f) {
                ++all_wrong_prediction_direction_frames;
            }
        }
        if (result.target.lead_active &&
            std::fabs(result.target.lead_x) > 0.0f) {
            // 方向/越过base检查覆盖全部实际前探，不再依赖旧反向delay投影出现。
            backward_delay_frames += result.target.base_aim_x < frame.control_center_x &&
                result.target.delay_compensation_x > 0.5f;
            if (result.target.lead_x >= 0.0f ||
                result.target.aim_x >=
                    result.target.delay_compensated_aim_x) {
                ++wrong_prediction_direction_frames;
            }
            // 每个实际非零MoveLeft前探都必须越过当前base；不要求先制造反向库存投影。
            if (result.target.aim_x >= result.target.base_aim_x) {
                ++prediction_not_ahead_of_base_frames;
                if (first_not_ahead_trace.empty()) {
                    first_not_ahead_trace =
                        "帧=" + std::to_string(index) +
                        "，base=" +
                        std::to_string(result.target.base_aim_x) +
                        "，delay=" +
                        std::to_string(result.target.delay_compensated_aim_x) +
                        "，final=" +
                        std::to_string(result.target.aim_x) +
                        "，lead=" +
                        std::to_string(result.target.lead_x) +
                        "，delay_dx=" +
                        std::to_string(result.target.delay_compensation_x);
                }
            }
        }
        if (result.has_command) {
            delayed_commands[index % kActuationDelayFrames] =
                result.command.dx_counts;
        }
    }

    std::cout << "HISTORICAL backward_delay_frames=" << backward_delay_frames << '\n';
    expect(lead_active_frames > 0,
           "原MoveLeft轨迹必须实际建立非零前探以覆盖全部方向检查");
    expect(wrong_prediction_direction_frames == 0,
           "全部实际MoveLeft前探必须沿世界运动向左，错误帧=" +
               std::to_string(wrong_prediction_direction_frames));
    expect(prediction_not_ahead_of_base_frames == 0,
           "全部实际MoveLeft最终预测点必须越过当前基础点，未越过帧=" +
               std::to_string(prediction_not_ahead_of_base_frames) +
               "，首帧=" + first_not_ahead_trace);
    std::cout << "COVERAGE MoveLeft active=" << lead_active_frames << " maxLead=" << maximum_lead_distance << '\n';
    expect(lead_active_frames > 0 &&
               all_wrong_prediction_direction_frames == 0 &&
               maximum_lead_distance >= 0.25f &&
               maximum_lead_distance <=
                   std::hypot(40.0f, 80.0f) *
                       config.max_prediction_lead_percent / 100.0f +
                       0.01f,
           "MoveLeft全程预测必须只向左，且前探受原几何上限约束，活动=" +
               std::to_string(lead_active_frames) + "，错向=" +
               std::to_string(all_wrong_prediction_direction_frames) +
               "，最大提前=" +
               std::to_string(maximum_lead_distance));
    expect(shifted_base_frames == 0,
           "prediction 只能移动最终点，基础瞄点必须保持模型框中央附近，偏移帧=" +
               std::to_string(shifted_base_frames));
}

void test_prediction_survives_short_world_motion_measurement_dips() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.40f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 12.0f;
    config.acquisition_range_percent = 100.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 16.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = true;
    config.prediction_establishment_ms = 150.0f;
    Aim aim(config);

    constexpr float kFrameSeconds = 1.0f / 60.0f;
    constexpr float kWorldPixelsPerFrame = -1.5f;
    constexpr float kCameraResponse = 0.50f;
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    float world_target_x = 40.0f;
    float camera_x = 0.0f;    FixtureBackground fixture_background;
    int delayed_command = 0;
    bool lead_armed = false;
    int armed_frames = 0;
    int lead_dropout_frames = 0;
    int lead_state_edges = 0;
    bool previous_lead_active = false;
    std::array<bool,5> stop_released{};
    std::array<bool,4> recovered_motion{};
    float previous_left=0.0f, previous_right=0.0f;
    std::chrono::steady_clock::time_point previous_source{};
    float qualified_direction=0.0f;
    double qualified_seconds=0.0;
    int strict_pairs=0;
    int public_opposed_commands=0;

    for (int index = 0; index < 180; ++index) {
        camera_x += delayed_command / config.counts_per_pixel_x *
            kCameraResponse;
        delayed_command = 0;
        // 原fixture每36帧暂停世界位置十帧（60Hz约166.7ms），并保留姿态变化。
        // 当前合同要求真实停止回基础，恢复时重新建立同源运动资格。
        const int phase = index % 36;
        if (phase < 20 || phase > 29) {
            world_target_x += kWorldPixelsPerFrame;
        }
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(
                static_cast<long long>(index * kFrameSeconds * 1000000.0f)));
        frame.control_at = frame.captured_at + std::chrono::milliseconds(1);
        frame.lock_active = true;
        const int pose_phase = index % 40;
        const float pose_progress = pose_phase <= 20
            ? static_cast<float>(pose_phase) / 20.0f
            : static_cast<float>(40 - pose_phase) / 20.0f;
        const float pose_x = -1.5f + 3.0f * pose_progress;
        const float pose_width = 40.0f - 2.0f + 4.0f * pose_progress;
        frame.detections = {
            body_box(
                160.0f + world_target_x - camera_x + pose_x,
                160.0f, pose_width, 80.0f)};
        fixture_background.observe(frame, camera_x);        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "短时世界运动低谷回归必须每帧保留合法目标");
        if (!result.has_target) continue;
        expect(std::isfinite(result.target.aim_x) && std::isfinite(result.target.aim_y) &&
                   std::isfinite(result.control.shaped_x_counts) &&
                   result.command.dx_counts * result.control.shaped_x_counts >= 0.0f &&
                   std::hypot(float(result.command.dx_counts),float(result.command.dy_counts)) <= config.max_counts_per_frame+0.001f,
               "停止/恢复夹具必须保留有限目标、当前整形方向及二维12-count上限");
        if(result.command.dx_counts*(result.target.aim_x-frame.control_center_x)<0.0f) ++public_opposed_commands;
        if(index>0) {
            const bool pair_valid=result.control.background_motion_use_x==AimBackgroundMotionUse::CONSUMED &&
                frame.background_motion_x.previous_sequence==frame.sequence-1 &&
                frame.background_motion_x.previous_captured_at==previous_source;
            expect(pair_valid,"停止/恢复必须保持真实连续同源BG pair，不能用缺测解释释放");
            if(pair_valid) ++strict_pairs;
            const float left=frame.detections.front().x1-previous_left-frame.background_motion_x.dx_roi_pixels;
            const float right=frame.detections.front().x2-previous_right-frame.background_motion_x.dx_roi_pixels;
            const float direction=left*right>0.0f ? (left>0.0f?1.0f:-1.0f):0.0f;
            const double source_dt=std::chrono::duration<double>(frame.captured_at-previous_source).count();
            if(direction!=0.0f) {
                if(direction!=qualified_direction) qualified_seconds=0.0;
                qualified_seconds+=source_dt;
                qualified_direction=direction;
            } else { qualified_seconds=0.0; qualified_direction=0.0f; }
        }
        previous_left=frame.detections.front().x1;
        previous_right=frame.detections.front().x2;
        previous_source=frame.captured_at;
        if(result.target.lead_active && !previous_lead_active) {
            expect(result.target.lead_x<0.0f && qualified_direction<0.0f && qualified_seconds>=0.150,
                   "重新提前必须有本段同源负向共同边150ms证据，不能继承反向前资格");
            std::cout << "RECOVER index=" << index << " evidence_seconds=" << qualified_seconds << '\n';
        }
        if(phase==29) stop_released[index/36]=std::fabs(result.target.aim_x-result.target.base_aim_x)<=0.001f;
        for(int cycle=0;cycle<4;++cycle) {
            if(index>=30+cycle*36 && index<=55+cycle*36 && result.target.lead_active && result.target.lead_x<0.0f)
                recovered_motion[cycle]=true;
        }
        // 最后174–179仅6帧，不能要求未来激活，但不得恢复旧的正向提前。
        if(index>=174) expect(result.target.lead_x<=0.001f,"截断恢复窗不得发出旧错误方向lead");
        if (result.target.lead_active) {
            lead_armed = true;
        }
        if (lead_armed) {
            ++armed_frames;
            if (!result.target.lead_active) {
                ++lead_dropout_frames;
            }
        }
        if (index > 0 && result.target.lead_active != previous_lead_active) {
            ++lead_state_edges;
        }
        previous_lead_active = result.target.lead_active;
        if (result.has_command) {
            delayed_command = result.command.dx_counts;
        }
    }

    expect(lead_armed && armed_frames >= 90,
           "短时世界运动低谷回归必须先建立足够长的 prediction 观察窗口");
    std::cout << "[历史低谷指纹] dropout=" << lead_dropout_frames << " edges=" << lead_state_edges
              << " public_opposed_commands=" << public_opposed_commands << '\n';
    expect(std::all_of(stop_released.begin(),stop_released.end(),[](bool v){return v;}) &&
               std::all_of(recovered_motion.begin(),recovered_motion.end(),[](bool v){return v;}) && strict_pairs==179,
           "每个真实停止窗口必须回基础，各完整恢复窗口必须重新同向提前");
    std::cout << "[历史低谷断言] passed=" << (lead_dropout_frames == 0 && lead_state_edges <= 1)
              << " 少于五帧的世界运动测量低谷不得让 prediction 周期性开关，掉线帧="
              << lead_dropout_frames << "，边沿=" << lead_state_edges << '\n';
}

void test_prediction_motion_candidate_tolerates_one_low_sample() {
    constexpr float kMinimumCounts = 0.25f;
    constexpr float kDeltaSeconds = 0.05f;
    constexpr float kEstablishmentSeconds = 0.15f;
    constexpr int kGraceFrames = 1;
    float candidate_seconds = 0.0f;
    int low_frames = 0;
    const auto update = [&](float measurement) {
        return aim::detail::update_prediction_motion_candidate(
            measurement, kMinimumCounts, kDeltaSeconds,
            kEstablishmentSeconds, kGraceFrames,
            candidate_seconds, low_frames);
    };

    expect(!update(-0.50f) && candidate_seconds < -0.049f &&
               low_frames == 0,
           "首次 prediction 候选必须按有效世界测量累计同向时长");
    expect(!update(0.0f) && candidate_seconds < -0.049f &&
               low_frames == 1,
           "单个低世界测量只能暂停首次确认，不能清空已有同向证据");
    const bool resumed_without_confirmation = update(-0.50f);
    const bool confirmed_after_resume = update(-0.50f);
    expect(!resumed_without_confirmation && confirmed_after_resume &&
               candidate_seconds < -0.149f && low_frames == 0,
           "单帧低谷后恢复同向测量必须继续累计并按原窗口确认");

    candidate_seconds = -0.10f;
    low_frames = 0;
    const bool first_low_confirmed = update(0.0f);
    const bool second_low_confirmed = update(0.0f);
    expect(!first_low_confirmed && !second_low_confirmed &&
               candidate_seconds == 0.0f && low_frames == 2,
           "连续第二个低世界测量必须清空候选，禁止拼接断续相机反馈");

    candidate_seconds = -0.10f;
    low_frames = 0;
    expect(!update(0.50f) && candidate_seconds > 0.049f &&
               candidate_seconds < 0.051f && low_frames == 0,
           "世界测量反向时必须从新方向重新计时，不能继承旧方向资格");
}

void test_prediction_motion_axis_requires_confirmed_stop() {
    constexpr float kDeltaSeconds = 1.0f / 60.0f;
    constexpr float kMinimumCounts = 0.25f;
    constexpr int kConfirmFrames = 5;
    constexpr float kBuildGain = 2.0f;
    constexpr float kReleaseGain = 120.0f;
    // 独立 prediction 状态使用 counts/second；60 FPS 下 1 count/frame
    // 等价于 60 counts/second。
    float velocity = 60.0f;
    int low_frames = 0;

    // 同向前馈从 1.0 降到 0.6 是速度变化，不是停止。它既不能朝零释放，
    // 也不能用停止增益逐帧复制新值，否则模型框动画会直接变成提前点晃动。
    aim::detail::update_prediction_velocity_axis(
        0.60f, 0.60f, kDeltaSeconds, kMinimumCounts, kConfirmFrames,
        kBuildGain, kReleaseGain, velocity, low_frames);
    expect(velocity > 59.0f && velocity < 60.0f && low_frames == 0,
           "同向世界运动幅值下降必须按持续运动增益平滑，不能复制框动画，实际=" +
               std::to_string(velocity));

    velocity = 60.0f;
    low_frames = 0;
    for (int index = 0; index < kConfirmFrames - 1; ++index) {
        aim::detail::update_prediction_velocity_axis(
            0.0f, 0.0f, kDeltaSeconds, kMinimumCounts, kConfirmFrames,
            kBuildGain, kReleaseGain, velocity, low_frames);
    }
    const float minimum_velocity = kMinimumCounts / kDeltaSeconds;
    expect(velocity > minimum_velocity &&
               low_frames == kConfirmFrames - 1,
           "少于五帧的低测量只能慢速保持 prediction，实际=" +
               std::to_string(velocity) + "，计数=" +
               std::to_string(low_frames));
    aim::detail::update_prediction_velocity_axis(
        0.0f, 0.0f, kDeltaSeconds, kMinimumCounts, kConfirmFrames,
        kBuildGain, kReleaseGain, velocity, low_frames);
    expect(velocity < minimum_velocity && low_frames == kConfirmFrames,
           "连续五帧低测量后必须快速释放 prediction，实际=" +
               std::to_string(velocity) + "，计数=" +
               std::to_string(low_frames));
}

void test_prediction_release_offset_is_slew_limited() {
    constexpr float kBoxDiagonal = 110.0f;
    constexpr float kMaximumSlew = 1.5f;
    constexpr float kDeltaSeconds = 1.0f / 240.0f;
    constexpr float kMaximumLeadPercent = 35.0f;
    const float maximum_step =
        kBoxDiagonal * kMaximumSlew * kDeltaSeconds;
    float offset_x = -22.0f;
    float offset_y = 0.0f;
    const float target_offset_x = 13.0f;
    const float target_offset_y = 0.0f;
    float maximum_observed_step = 0.0f;

    for (int index = 0; index < 200; ++index) {
        const float previous_x = offset_x;
        const float previous_y = offset_y;
        aim::detail::slew_prediction_offset(
            target_offset_x, target_offset_y,
            target_offset_x, target_offset_y,
            kBoxDiagonal, kMaximumLeadPercent, kMaximumSlew,
            kDeltaSeconds, offset_x, offset_y);
        maximum_observed_step = std::max(
            maximum_observed_step,
            std::hypot(offset_x - previous_x, offset_y - previous_y));
    }

    expect(maximum_observed_step <= maximum_step + 0.001f,
           "prediction 退出回收到延迟点时不得绕过偏移限速，最大步长=" +
               std::to_string(maximum_observed_step) + "，上限=" +
               std::to_string(maximum_step));
    expect(std::hypot(offset_x - target_offset_x,
                      offset_y - target_offset_y) <= 0.001f,
           "prediction 退出限速最终必须准确回到延迟补偿点，残差=" +
               std::to_string(std::hypot(
                   offset_x - target_offset_x,
                   offset_y - target_offset_y)));
}

void test_prediction_pullback_command_requires_causal_world_motion() {
    constexpr float kMinimumWorldCounts = 0.25f;
    const auto allowed = [&](float desired_counts, float final_error_pixels,
                             float world_measurement_counts,
                             float prediction_direction) {
        return aim::detail::prediction_pullback_command_allowed(
            desired_counts, final_error_pixels, world_measurement_counts,
            prediction_direction,
            kMinimumWorldCounts);
    };

    expect(allowed(0.8f, 1.0f, -0.5f, -1.0f),
           "X 轴命令朝当前最终点且世界测量支持历史 prediction 时必须放行");
    expect(!allowed(-0.8f, 1.0f, -0.5f, -1.0f),
           "命令背离当前最终点时必须继续执行反拉停发");
    expect(allowed(0.8f, 3.0f, -0.5f, -1.0f),
           "库存补偿生效后，保持带外朝最终点的正确制动也必须放行");
    expect(!allowed(0.8f, 1.0f, -0.25f, -1.0f),
           "世界测量处于 prediction 噪声门槛时不得放行");
    expect(!allowed(0.8f, 1.0f, 0.5f, -1.0f),
           "世界测量背离历史 prediction 时不得放行");
    expect(!allowed(0.8f, 1.0f, -0.5f, 0.0f),
           "没有有效历史 prediction 方向时不得放行");
}

void test_prediction_inventory_brake_is_short_and_minimal() {
    constexpr int kMaximumFrames = 0;
    expect(!aim::detail::prediction_inventory_brake_allowed(
               1, 0, kMaximumFrames) &&
               !aim::detail::prediction_inventory_brake_allowed(
                   -1, 0, kMaximumFrames),
           "公开 prediction 点保持带外不得再发送任何反向库存制动");
    expect(!aim::detail::prediction_inventory_brake_allowed(
               2, 0, kMaximumFrames) &&
               !aim::detail::prediction_inventory_brake_allowed(
                   -2, 0, kMaximumFrames),
           "反向库存制动不得发送超过 1 count 的可见脉冲");
}

void test_prediction_closed_loop_keeps_visible_left_lead_without_pullback() {
    constexpr float kFrameSeconds = 1.0f / 240.0f;
    constexpr int kActuationDelayFrames = 4;
    constexpr int kMovingFrames = 1100;
    constexpr int kFrameCount = 1260;
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.40f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 12.0f;
    config.acquisition_range_percent = 100.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 16.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = true;
    config.prediction_establishment_ms = 150.0f;
    Aim aim(config);

    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    std::array<int, kActuationDelayFrames> delayed_commands{};
    float world_target_x = -12.0f;
    float camera_x = 0.0f;    FixtureBackground fixture_background;
    bool previous_lead_active = false;
    float previous_forecast_x = 0.0f;
    bool previous_forecast_valid = false;
    int moving_lead_frames = 0;
    int moving_lead_edges = 0;
    int pullback_command_frames = 0;
    int moving_direction_switches = 0;
    int previous_nonzero_command_sign = 0;
    int stop_tail_command_frames = 0;
    int stop_tail_lead_frames = 0;
    std::vector<float> moving_base_offsets;
    std::vector<float> moving_forecast_distances;
    std::vector<float> moving_forecast_steps;
    std::vector<float> moving_required_distances;

    for (int index = 0; index < kFrameCount; ++index) {
        const int delay_slot = index % kActuationDelayFrames;
        camera_x += delayed_commands[delay_slot] /
            config.counts_per_pixel_x * 0.18f;
        delayed_commands[delay_slot] = 0;
        if (index < kMovingFrames) {
            world_target_x -= 0.65f;
        }

        // 高频中心与宽度扰动近似人物步态和模型框动画；真实平移仍只由
        // world_target_x 表达。prediction 必须平滑世界运动，不能把框动画
        // 变成逐帧提前量跳动。
        const float animation_scale = index < kMovingFrames ? 1.0f : 0.0f;
        const float animation_x = animation_scale * 0.35f *
            std::sin(index * 0.73f);
        const float animation_width = 40.0f +
            animation_scale * 3.0f * std::sin(index * 0.51f);
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(
                static_cast<long long>(index * 1000000.0f / 240.0f)));
        frame.control_at = frame.captured_at + std::chrono::milliseconds(1);
        frame.lock_active = true;
        frame.detections = {body_box(
            160.0f + world_target_x - camera_x + animation_x,
            160.0f, animation_width, 80.0f)};
        fixture_background.observe(frame, camera_x);        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "prediction 闭环提前回归必须逐帧保留合法目标");
        if (!result.has_target) continue;

        const int command_x = result.has_command
            ? result.command.dx_counts : 0;
        if (result.has_command) {
            delayed_commands[delay_slot] = command_x;
        }
        if (index >= 500 && index < kMovingFrames) {
            if (result.target.lead_active != previous_lead_active) {
                ++moving_lead_edges;
            }
            if (result.target.lead_active) {
                ++moving_lead_frames;
                const float forecast_x = result.target.aim_x -
                    result.target.base_aim_x;
                moving_base_offsets.push_back(
                    result.target.base_aim_x - frame.control_center_x);
                moving_forecast_distances.push_back(-forecast_x);
                // 时间下界是本夹具真实世界速度跨越一次配置延迟加实际帧龄。
                const float age_seconds = std::chrono::duration<float>(
                    frame.control_at - frame.captured_at).count();
                const float required_distance = 0.65f / kFrameSeconds *
                    (config.control_delay_ms / 1000.0f + age_seconds);
                moving_required_distances.push_back(required_distance);
                const float geometry_limit = std::hypot(
                    result.target.x2 - result.target.x1,
                    result.target.y2 - result.target.y1) *
                    config.max_prediction_lead_percent / 100.0f;
                expect(std::isfinite(forecast_x) && forecast_x < 0.0f &&
                           std::fabs(forecast_x) <= geometry_limit + 0.001f,
                       "实际MoveLeft前探必须有限、向左且不越当前几何上限");
                if (previous_forecast_valid) {
                    moving_forecast_steps.push_back(
                        std::fabs(forecast_x - previous_forecast_x));
                }
                previous_forecast_x = forecast_x;
                previous_forecast_valid = true;
            } else {
                previous_forecast_valid = false;
            }
            if (command_x > 0) {
                ++pullback_command_frames;
            }
            const int command_sign = command_x < 0 ? -1 :
                command_x > 0 ? 1 : 0;
            if (command_sign != 0) {
                if (previous_nonzero_command_sign != 0 &&
                    command_sign != previous_nonzero_command_sign) {
                    ++moving_direction_switches;
                }
                previous_nonzero_command_sign = command_sign;
            }
        }
        if (index >= kFrameCount - 40) {
            if (command_x != 0) ++stop_tail_command_frames;
            if (std::fabs(result.target.lead_x) > 0.25f) {
                ++stop_tail_lead_frames;
            }
        }
        previous_lead_active = result.target.lead_active;
    }

    std::sort(moving_base_offsets.begin(), moving_base_offsets.end());
    std::sort(
        moving_forecast_distances.begin(), moving_forecast_distances.end());
    std::sort(moving_forecast_steps.begin(), moving_forecast_steps.end());
    const auto percentile = [](const std::vector<float>& values,
                               float fraction) {
        if (values.empty()) return 0.0f;
        const std::size_t index = std::min(
            values.size() - 1,
            static_cast<std::size_t>(values.size() * fraction));
        return values[index];
    };
    const float base_offset_p50 = percentile(moving_base_offsets, 0.50f);
    const float forecast_p50 =
        percentile(moving_forecast_distances, 0.50f);
    const float forecast_step_p95 =
        percentile(moving_forecast_steps, 0.95f);

    expect(moving_lead_frames >= 570 && moving_lead_edges <= 2,
           "持续 MoveLeft 中 prediction 不得在追上后释放并重新进入，活动帧=" +
               std::to_string(moving_lead_frames) + "，边沿=" +
               std::to_string(moving_lead_edges));
    expect(pullback_command_frames == 0 && moving_direction_switches == 0,
           "持续 MoveLeft 中不得退回基础点并产生向右拉回，拉回帧=" +
               std::to_string(pullback_command_frames) + "，换向=" +
               std::to_string(moving_direction_switches));
    expect(!moving_required_distances.empty(),
           "时间预测合同必须有非空运动观察");
    std::sort(moving_required_distances.begin(), moving_required_distances.end());
    const float required_distance_p50 = percentile(moving_required_distances, 0.50f);
    std::cout << "MoveLeft actual/one-horizon/nominal=" << forecast_p50 << "/"
              << required_distance_p50 << "/" << required_distance_p50 * 1.5f << '\n';
    expect(base_offset_p50 >= 0.75f && forecast_p50 >= required_distance_p50,
           "预测最终点必须覆盖控制稳态误差，使准星实际位于 MoveLeft 基础点前方，基础点相对准星 P50=" +
               std::to_string(base_offset_p50) + "，最终点前探 P50=" +
               std::to_string(forecast_p50));
    expect(forecast_step_p95 <= 0.75f,
           "人物框动画下 prediction 前探不得逐帧晃动，前探阶跃 P95=" +
               std::to_string(forecast_step_p95));
    expect(stop_tail_command_frames == 0 && stop_tail_lead_frames == 0,
           "人物真实停止后水平 prediction 和命令必须在尾部持续归零，命令帧=" +
               std::to_string(stop_tail_command_frames) + "，预测帧=" +
               std::to_string(stop_tail_lead_frames));
}

void test_horizontal_prediction_does_not_block_vertical_height_correction() {
    constexpr int kActuationDelayFrames = 4;
    constexpr int kFrameCount = 1200;
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.40f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 12.0f;
    config.acquisition_range_percent = 100.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 16.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = true;
    config.prediction_establishment_ms = 150.0f;
    Aim aim(config);

    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    std::array<int, kActuationDelayFrames> delayed_commands_x{};
    std::array<int, kActuationDelayFrames> delayed_commands_y{};
    float world_target_x = -12.0f;
    constexpr float kWorldTargetYOffset = 25.0f;
    float camera_x = 0.0f;    FixtureBackground fixture_background;
    float camera_y = 0.0f;
    int far_vertical_stop_frames = 0;
    int medium_vertical_stop_frames = 0;
    int maximum_far_vertical_stop_run = 0;
    int current_far_vertical_stop_run = 0;
    int vertical_prediction_frames = 0;
    int all_vertical_prediction_frames = 0;
    float maximum_vertical_prediction_offset = 0.0f;
    float maximum_all_vertical_prediction_offset = 0.0f;
    std::string first_vertical_prediction_trace;
    std::string first_medium_stop_trace;
    std::vector<float> settled_vertical_errors;

    for (int index = 0; index < kFrameCount; ++index) {
        const int delay_slot = index % kActuationDelayFrames;
        camera_x += delayed_commands_x[delay_slot] /
            config.counts_per_pixel_x * 0.18f;
        camera_y += delayed_commands_y[delay_slot] /
            config.counts_per_pixel_y * 0.18f;
        delayed_commands_x[delay_slot] = 0;
        delayed_commands_y[delay_slot] = 0;
        world_target_x -= 0.65f;

        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(
                static_cast<long long>(index * 1000000.0f / 240.0f)));
        frame.control_at = frame.captured_at + std::chrono::milliseconds(1);
        frame.lock_active = true;
        // body_aim_height_ratio=0.35 时，80 px 身体框的瞄点比框中心高
        // 12 px。这里显式补回该偏移，使真实指定高度只由相机闭环改变。
        frame.detections = {body_box(
            160.0f + world_target_x - camera_x,
            172.0f + kWorldTargetYOffset - camera_y,
            40.0f, 80.0f)};
        fixture_background.observe(frame, camera_x);        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "二维 prediction 高度闭环必须逐帧保留合法目标");
        if (!result.has_target) continue;

        const int command_x = result.has_command
            ? result.command.dx_counts : 0;
        const int command_y = result.has_command
            ? result.command.dy_counts : 0;
        if (result.has_command) {
            delayed_commands_x[delay_slot] = command_x;
            delayed_commands_y[delay_slot] = command_y;
        }
        const float all_vertical_prediction_offset =
            std::fabs(result.target.lead_y);
        maximum_all_vertical_prediction_offset = std::max(
            maximum_all_vertical_prediction_offset,
            all_vertical_prediction_offset);
        if (all_vertical_prediction_offset > 0.25f) {
            ++all_vertical_prediction_frames;
            if (first_vertical_prediction_trace.empty()) {
                first_vertical_prediction_trace =
                    "帧=" + std::to_string(index) +
                    "，base_y=" + std::to_string(
                        result.target.base_aim_y) +
                    "，prediction_y=" + std::to_string(
                        result.target.prediction_aim_y) +
                    "，lead_y=" + std::to_string(result.target.lead_y);
            }
        }

        if (index >= 400) {
            const float vertical_error =
                std::fabs(result.target.base_aim_y - frame.control_center_y);
            const float vertical_prediction_offset =
                std::fabs(result.target.lead_y);
            settled_vertical_errors.push_back(vertical_error);
            maximum_vertical_prediction_offset = std::max(
                maximum_vertical_prediction_offset,
                vertical_prediction_offset);
            if (vertical_prediction_offset > 0.25f) {
                ++vertical_prediction_frames;
            }
            if (vertical_error > 3.0f && command_y == 0) {
                ++medium_vertical_stop_frames;
                if (first_medium_stop_trace.empty()) {
                    first_medium_stop_trace =
                        "帧=" + std::to_string(index) +
                        "，base_y=" +
                        std::to_string(result.target.base_aim_y) +
                        "，delay_y=" + std::to_string(
                            result.target.delay_compensated_aim_y) +
                        "，final_y=" +
                        std::to_string(result.target.aim_y) +
                        "，lead_y=" +
                        std::to_string(result.target.lead_y);
                }
            }
            if (vertical_error > 8.0f && command_y == 0) {
                ++far_vertical_stop_frames;
                ++current_far_vertical_stop_run;
                maximum_far_vertical_stop_run = std::max(
                    maximum_far_vertical_stop_run,
                    current_far_vertical_stop_run);
            } else {
                current_far_vertical_stop_run = 0;
            }
        }
    }

    std::sort(settled_vertical_errors.begin(),
              settled_vertical_errors.end());
    const std::size_t p95_index = std::min(
        settled_vertical_errors.size() - 1,
        static_cast<std::size_t>(settled_vertical_errors.size() * 0.95f));
    const float vertical_error_p95 = settled_vertical_errors[p95_index];
    expect(vertical_error_p95 <= 5.0f && far_vertical_stop_frames == 0 &&
               medium_vertical_stop_frames == 0 &&
               maximum_far_vertical_stop_run == 0 &&
               vertical_prediction_frames == 0 &&
               maximum_all_vertical_prediction_offset <= 2.0f,
           "水平 prediction 不得阻断 Y 轴回到配置高度，误差 P95=" +
               std::to_string(vertical_error_p95) + "，远距停发帧=" +
               std::to_string(far_vertical_stop_frames) + "，最长连续=" +
               std::to_string(maximum_far_vertical_stop_run) +
               "，中距停发帧=" +
               std::to_string(medium_vertical_stop_frames) +
               "，Y prediction 帧=" +
               std::to_string(vertical_prediction_frames) +
               "，最大 Y prediction 偏移=" +
               std::to_string(maximum_vertical_prediction_offset) +
               "，全程 Y prediction 帧=" +
               std::to_string(all_vertical_prediction_frames) +
               "，全程最大 Y prediction 偏移=" +
               std::to_string(maximum_all_vertical_prediction_offset) +
               "，首个 Y prediction=" + first_vertical_prediction_trace +
               "，首个中距停发=" + first_medium_stop_trace);
}

void test_vertical_pullback_hold_releases_while_horizontal_prediction_continues() {
    constexpr int kActuationDelayFrames = 4;
    constexpr int kVerticalMovingFrames = 520;
    constexpr int kFrameCount = 1400;
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.40f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 12.0f;
    config.acquisition_range_percent = 100.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 16.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = true;
    config.prediction_establishment_ms = 150.0f;
    Aim aim(config);
    AimConfig y_basic_config=config;
    y_basic_config.enable_prediction=false;
    Aim y_basic(y_basic_config);

    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    std::array<int, kActuationDelayFrames> delayed_commands_x{};
    std::array<int, kActuationDelayFrames> delayed_commands_y{};
    float world_target_x = -12.0f;
    float world_target_y = 24.0f;
    float camera_x = 0.0f;    FixtureBackground fixture_background;
    float camera_y = 0.0f;
    int moving_vertical_lead_frames = 0;
    int early_vertical_correction_frames = 0;
    int late_vertical_stop_frames = 0;
    int late_vertical_correction_frames = 0;
    std::vector<float> late_vertical_errors;
    float late_max_base_error=0.0f;
    float late_max_actual_error=0.0f;

    for (int index = 0; index < kFrameCount; ++index) {
        const int delay_slot = index % kActuationDelayFrames;
        camera_x += delayed_commands_x[delay_slot] /
            config.counts_per_pixel_x * 0.18f;
        camera_y += delayed_commands_y[delay_slot] /
            config.counts_per_pixel_y * 0.18f;
        delayed_commands_x[delay_slot] = 0;
        delayed_commands_y[delay_slot] = 0;
        world_target_x -= 0.65f;
        if (index < kVerticalMovingFrames) {
            world_target_y -= 0.80f;
        } else if (index == kVerticalMovingFrames) {
            // 目标停止时叠加一次向旧 prediction 反侧的姿态/观测偏移，
            // 模拟真机归位阶段把基础 Y 点推离准星的窗口。
            world_target_y += 20.0f;
        }

        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(
                static_cast<long long>(index * 1000000.0f / 240.0f)));
        frame.control_at = frame.captured_at + std::chrono::milliseconds(1);
        frame.lock_active = true;
        frame.detections = {body_box(
            160.0f + world_target_x - camera_x,
            172.0f + world_target_y - camera_y,
            40.0f, 80.0f)};
        fixture_background.observe(frame, camera_x);        const AimResult result = aim.process(frame);
        expect_y_source_base(result,y_basic.process(frame),config);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "逐轴反拉释放回归必须逐帧保留合法目标");
        if (!result.has_target) continue;

        const int command_x = result.has_command
            ? result.command.dx_counts : 0;
        const int command_y = result.has_command
            ? result.command.dy_counts : 0;
        if (result.has_command) {
            delayed_commands_x[delay_slot] = command_x;
            delayed_commands_y[delay_slot] = command_y;
        }
        if (index >= 300 && index < kVerticalMovingFrames &&
            result.target.lead_active && result.target.lead_y < -0.25f) {
            ++moving_vertical_lead_frames;
        }
        // 旧 Y 门禁会无条件服从历史向上 prediction，必须等满 300 ms
        // 超时后才允许向下恢复高度。当前世界测量仍支持历史方向时，向下
        // 命令实际是在追当前最终点，应与 X 轴一样立即因果放行。
        if (index > kVerticalMovingFrames &&
            index <= kVerticalMovingFrames + 60) {
            const float vertical_error =
                result.target.base_aim_y - frame.control_center_y;
            if (vertical_error > 3.0f && command_y > 0) {
                ++early_vertical_correction_frames;
            }
        }
        if (index >= kVerticalMovingFrames + 72) {
            late_max_base_error=std::max(late_max_base_error,std::fabs(result.target.base_aim_y-frame.control_center_y));
            late_max_actual_error=std::max(late_max_actual_error,std::fabs(world_target_y-camera_y));
            const float vertical_error =
                std::fabs(result.target.base_aim_y - frame.control_center_y);
            if (vertical_error > 3.0f && command_y > 0) {
                ++late_vertical_correction_frames;
            }
            if (index >= kVerticalMovingFrames + 180) {
                late_vertical_errors.push_back(vertical_error);
                if (vertical_error > 3.0f && command_y == 0) {
                    ++late_vertical_stop_frames;
                }
            }
        }
    }

    std::sort(late_vertical_errors.begin(), late_vertical_errors.end());
    const std::size_t p95_index = std::min(
        late_vertical_errors.size() - 1,
        static_cast<std::size_t>(late_vertical_errors.size() * 0.95f));
    const float late_vertical_error_p95 = late_vertical_errors[p95_index];
    expect_y_timing_history(true, moving_vertical_lead_frames >= 60,
           "逐轴反拉释放回归必须先建立真实 Y prediction，活动帧=" +
               std::to_string(moving_vertical_lead_frames));
    std::cout << "[历史Yhold] late_correct=" << late_vertical_correction_frames << " max_base/actual=" << late_max_base_error << "/" << late_max_actual_error << '\n';
    expect(early_vertical_correction_frames > 0 &&
               late_vertical_stop_frames == 0 &&
               (late_vertical_correction_frames > 0 ||
                (late_max_base_error <= 3.0f && late_max_actual_error <= 3.0f)) &&
               late_vertical_error_p95 <= 5.0f,
           "Y 运动停止后不得因 X prediction 继续活动而永久停发，高度误差 P95=" +
               std::to_string(late_vertical_error_p95) +
               "，超时前纠正帧=" +
               std::to_string(early_vertical_correction_frames) +
               "，停发帧=" + std::to_string(late_vertical_stop_frames) +
               "，纠正帧=" +
               std::to_string(late_vertical_correction_frames));
}

void test_prediction_pullback_timeout_has_no_absolute_velocity_mode() {
    constexpr int kActuationDelayFrames = 4;
    constexpr int kVerticalMovingFrames = 520;
    constexpr int kFrameCount = 1400;
    struct Trace {
        int moving_vertical_lead_frames = 0;
        int late_vertical_stop_frames = 0;
        int late_vertical_correction_frames = 0;
        int late_positive_commands = 0;
        float late_max_actual_error = 0.0f;
        float late_max_base_error = 0.0f;
    };

    const auto run = [&]() {
        AimConfig config;
        config.min_confirmed_hits = 1;
        config.deadzone_pixels = 0.0f;
        config.smoothing = 0.475f;
        config.counts_per_pixel_x = 0.40f;
        // 该标定把公开几何轨迹换算到旧 60 counts/s 资格的高侧；
        // 测试仍只观察 Aim::process() 返回的目标和命令。
        config.counts_per_pixel_y = 4.00f;
        config.max_counts_per_frame = 12.0f;
        config.acquisition_range_percent = 100.0f;
        config.enable_delay_compensation = true;
        config.control_delay_ms = 15.0f;
        config.max_delay_compensation_ms = 16.0f;
        config.max_delay_compensation_percent = 15.0f;
        config.enable_prediction = true;
        Aim aim(config);
    AimConfig y_basic_config=config;
    y_basic_config.enable_prediction=false;
    Aim y_basic(y_basic_config);

        const auto base = std::chrono::steady_clock::now() +
            std::chrono::seconds(1);
        std::array<int, kActuationDelayFrames> delayed_commands_x{};
        std::array<int, kActuationDelayFrames> delayed_commands_y{};
        float world_target_x = -12.0f;
        float world_target_y = 24.0f;
        float camera_x = 0.0f;        FixtureBackground fixture_background;
        float camera_y = 0.0f;
        Trace trace;

        for (int index = 0; index < kFrameCount; ++index) {
            const int delay_slot = index % kActuationDelayFrames;
            camera_x += delayed_commands_x[delay_slot] /
                config.counts_per_pixel_x * 0.18f;
            camera_y += delayed_commands_y[delay_slot] /
                config.counts_per_pixel_y * 0.18f;
            delayed_commands_x[delay_slot] = 0;
            delayed_commands_y[delay_slot] = 0;
            world_target_x -= 0.65f;
            if (index < kVerticalMovingFrames) {
                world_target_y -= 1.0f / 12.0f;
            } else {
                world_target_y += 0.25f;
            }

            AimFrame frame = make_frame(
                static_cast<std::uint64_t>(index + 1),
                base + std::chrono::microseconds(
                    static_cast<long long>(
                        index * 1000000.0f / 240.0f)));
            frame.control_at =
                frame.captured_at + std::chrono::milliseconds(1);
            frame.lock_active = true;
            frame.detections = {body_box(
                160.0f + world_target_x - camera_x,
                172.0f + world_target_y - camera_y,
                40.0f, 80.0f)};
            fixture_background.observe(frame, camera_x);            const AimResult result = aim.process(frame);
        expect_y_source_base(result,y_basic.process(frame),config);
            expect(result.status == AimStatus::SUCCESS && result.has_target,
                   "Y pullback 无速度模式回归必须逐帧保留合法目标");
            if (!result.has_target) continue;

            const int command_x = result.has_command
                ? result.command.dx_counts : 0;
            const int command_y = result.has_command
                ? result.command.dy_counts : 0;
            if (result.has_command) {
                delayed_commands_x[delay_slot] = command_x;
                delayed_commands_y[delay_slot] = command_y;
            }
            if (index >= 300 && index < kVerticalMovingFrames &&
                result.target.lead_active && result.target.lead_y < -0.25f) {
                ++trace.moving_vertical_lead_frames;
            }
            if (index >= kVerticalMovingFrames + 180) {
                trace.late_positive_commands += command_y>0 ? 1 : 0;
                trace.late_max_actual_error=std::max(trace.late_max_actual_error,std::fabs(world_target_y-camera_y));
                trace.late_max_base_error=std::max(trace.late_max_base_error,std::fabs(result.target.base_aim_y-frame.control_center_y));
                const float vertical_error =
                    std::fabs(result.target.base_aim_y -
                              frame.control_center_y);
                if (vertical_error > 3.0f && command_y == 0) {
                    ++trace.late_vertical_stop_frames;
                }
                if (vertical_error > 3.0f && command_y > 0) {
                    ++trace.late_vertical_correction_frames;
                }
            }
        }
        return trace;
    };

    const Trace trace = run();
    expect_y_timing_history(true, trace.moving_vertical_lead_frames >= 60,
           "固定 320 ROI/真实时序轨迹必须先建立 Y prediction，活动帧=" +
               std::to_string(trace.moving_vertical_lead_frames));
    std::cout << "[历史Ytimeout] late_correct=" << trace.late_vertical_correction_frames << " positive/max_base/actual=" << trace.late_positive_commands << "/" << trace.late_max_base_error << "/" << trace.late_max_actual_error << '\n';
    expect(trace.late_vertical_stop_frames == 0 &&
               (trace.late_vertical_correction_frames > 0 ||
                (trace.late_max_base_error <= 3.0f && trace.late_max_actual_error <= 3.0f && trace.late_positive_commands > 0)),
           "同一 Y hold 超过 300 ms 后不得再用固定 counts/s 阻止释放，停发/纠正帧=" +
               std::to_string(trace.late_vertical_stop_frames) + "/" +
               std::to_string(trace.late_vertical_correction_frames));
}

void test_horizontal_prediction_rejects_delayed_vertical_camera_feedback() {
    constexpr int kActuationDelayFrames = 10;
    constexpr int kFrameCount = 1600;
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.40f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 12.0f;
    config.acquisition_range_percent = 100.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 40.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = true;
    config.max_prediction_horizon_ms = 16.0f;
    Aim aim(config);

    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    std::array<int, kActuationDelayFrames> delayed_commands_x{};
    std::array<int, kActuationDelayFrames> delayed_commands_y{};
    float world_target_x = -12.0f;
    constexpr float kWorldTargetYOffset = 38.0f;
    float camera_x = 0.0f;    FixtureBackground fixture_background;
    float camera_y = 0.0f;
    int vertical_prediction_frames = 0;
    float maximum_vertical_prediction_offset = 0.0f;
    std::vector<float> settled_vertical_errors;
    std::vector<float> horizontal_prediction_offsets;
    std::vector<float> horizontal_prediction_second_differences;
    std::vector<float> legacy_control_second_differences;
    std::vector<float> coherent_control_second_differences;
    float previous_horizontal_prediction_offset = 0.0f;
    float previous_previous_horizontal_prediction_offset = 0.0f;
    float legacy_control_offset = 0.0f;
    float coherent_control_offset = 0.0f;
    float previous_legacy_control_target = 0.0f;
    float previous_previous_legacy_control_target = 0.0f;
    float previous_coherent_control_target = 0.0f;
    float previous_previous_coherent_control_target = 0.0f;
    int horizontal_prediction_samples = 0;
    int horizontal_control_samples = 0;
    int horizontal_command_state_changes = 0;
    bool previous_horizontal_command_active = false;
    int current_horizontal_stop_frames = 0;
    int longest_horizontal_stop_frames = 0;

    for (int index = 0; index < kFrameCount; ++index) {
        const int delay_slot = index % kActuationDelayFrames;
        camera_x += delayed_commands_x[delay_slot] /
            config.counts_per_pixel_x * 0.15f;
        camera_y += delayed_commands_y[delay_slot] /
            config.counts_per_pixel_y * 0.15f;
        delayed_commands_x[delay_slot] = 0;
        delayed_commands_y[delay_slot] = 0;
        world_target_x -= 0.65f;

        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(
                static_cast<long long>(index * 1000000.0f / 240.0f)));
        frame.control_at = frame.captured_at + std::chrono::milliseconds(1);
        frame.lock_active = true;
        frame.detections = {body_box(
            160.0f + world_target_x - camera_x,
            172.0f + kWorldTargetYOffset - camera_y,
            40.0f, 80.0f)};
        fixture_background.observe(frame, camera_x);        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "长延迟二维反馈回归必须逐帧保留合法目标");
        if (!result.has_target) continue;

        const int command_x = result.has_command
            ? result.command.dx_counts : 0;
        const int command_y = result.has_command
            ? result.command.dy_counts : 0;
        if (result.has_command) {
            delayed_commands_x[delay_slot] = command_x;
            delayed_commands_y[delay_slot] = command_y;
        }
        const float prediction_alpha = result.target.lead_active
            ? 0.35f : 0.12f;
        const float legacy_control_target_offset =
            result.target.aim_x - result.target.delay_compensated_aim_x;
        legacy_control_offset +=
            (legacy_control_target_offset - legacy_control_offset) *
            prediction_alpha;
        const float legacy_control_target =
            result.target.delay_compensated_aim_x + legacy_control_offset;
        const float coherent_control_target_offset =
            result.target.aim_x - result.target.base_aim_x;
        coherent_control_offset +=
            (coherent_control_target_offset - coherent_control_offset) *
            prediction_alpha;
        const float coherent_control_target =
            result.target.base_aim_x + coherent_control_offset;
        if (index >= 500) {
            const float horizontal_prediction_offset =
                result.target.aim_x - result.target.base_aim_x;
            horizontal_prediction_offsets.push_back(
                std::fabs(horizontal_prediction_offset));
            if (horizontal_prediction_samples >= 2) {
                horizontal_prediction_second_differences.push_back(std::fabs(
                    horizontal_prediction_offset -
                    2.0f * previous_horizontal_prediction_offset +
                    previous_previous_horizontal_prediction_offset));
            }
            previous_previous_horizontal_prediction_offset =
                previous_horizontal_prediction_offset;
            previous_horizontal_prediction_offset =
                horizontal_prediction_offset;
            ++horizontal_prediction_samples;
            if (horizontal_control_samples >= 2) {
                legacy_control_second_differences.push_back(std::fabs(
                    legacy_control_target -
                    2.0f * previous_legacy_control_target +
                    previous_previous_legacy_control_target));
                coherent_control_second_differences.push_back(std::fabs(
                    coherent_control_target -
                    2.0f * previous_coherent_control_target +
                    previous_previous_coherent_control_target));
            }
            previous_previous_legacy_control_target =
                previous_legacy_control_target;
            previous_legacy_control_target = legacy_control_target;
            previous_previous_coherent_control_target =
                previous_coherent_control_target;
            previous_coherent_control_target = coherent_control_target;
            ++horizontal_control_samples;
            const bool horizontal_command_active = command_x != 0;
            if (horizontal_command_active !=
                previous_horizontal_command_active) {
                ++horizontal_command_state_changes;
            }
            if (horizontal_command_active) {
                current_horizontal_stop_frames = 0;
            } else {
                ++current_horizontal_stop_frames;
                longest_horizontal_stop_frames = std::max(
                    longest_horizontal_stop_frames,
                    current_horizontal_stop_frames);
            }
            previous_horizontal_command_active = horizontal_command_active;
            const float vertical_error = std::fabs(
                result.target.base_aim_y - frame.control_center_y);
            const float vertical_prediction_offset =
                std::fabs(result.target.lead_y);
            settled_vertical_errors.push_back(vertical_error);
            maximum_vertical_prediction_offset = std::max(
                maximum_vertical_prediction_offset,
                vertical_prediction_offset);
            if (vertical_prediction_offset > 0.25f) {
                ++vertical_prediction_frames;
            }
        }
    }

    std::sort(settled_vertical_errors.begin(),
              settled_vertical_errors.end());
    const std::size_t p95_index = std::min(
        settled_vertical_errors.size() - 1,
        static_cast<std::size_t>(settled_vertical_errors.size() * 0.95f));
    const float vertical_error_p95 = settled_vertical_errors[p95_index];
    std::sort(horizontal_prediction_offsets.begin(),
              horizontal_prediction_offsets.end());
    std::sort(horizontal_prediction_second_differences.begin(),
              horizontal_prediction_second_differences.end());
    std::sort(legacy_control_second_differences.begin(),
              legacy_control_second_differences.end());
    std::sort(coherent_control_second_differences.begin(),
              coherent_control_second_differences.end());
    const float horizontal_offset_p95 = horizontal_prediction_offsets[
        std::min(
            horizontal_prediction_offsets.size() - 1,
            static_cast<std::size_t>(
                horizontal_prediction_offsets.size() * 0.95f))];
    const float horizontal_second_difference_p95 =
        horizontal_prediction_second_differences[
            std::min(
                horizontal_prediction_second_differences.size() - 1,
                static_cast<std::size_t>(
                    horizontal_prediction_second_differences.size() *
                    0.95f))];
    const auto p95 = [](const std::vector<float>& values) {
        return values[std::min(
            values.size() - 1,
            static_cast<std::size_t>(values.size() * 0.95f))];
    };
    const float legacy_control_second_difference_p95 =
        p95(legacy_control_second_differences);
    const float coherent_control_second_difference_p95 =
        p95(coherent_control_second_differences);
    expect(vertical_error_p95 <= 6.0f &&
               vertical_prediction_frames == 0 &&
               maximum_vertical_prediction_offset <= 0.25f,
           "10 帧相机反馈不得自激建立 Y prediction，高度误差 P95=" +
               std::to_string(vertical_error_p95) +
               "，Y prediction 帧=" +
               std::to_string(vertical_prediction_frames) +
               "，最大 Y prediction 偏移=" +
               std::to_string(maximum_vertical_prediction_offset));
    expect(!settled_vertical_errors.empty() && !horizontal_prediction_offsets.empty() &&
               !coherent_control_second_differences.empty(),
           "40ms原XY闭环必须具有真实误差、前探与控制二阶样本");
    std::cout << "COVERAGE 40ms Y=" << settled_vertical_errors.size() << " forecast=" << horizontal_prediction_offsets.size()
              << " control=" << coherent_control_second_differences.size() << " absoluteD2=" << coherent_control_second_difference_p95
              << " toggles=" << horizontal_command_state_changes << " longestStop=" << longest_horizontal_stop_frames << '\n';
    const float maximum_world_forecast = std::hypot(40.0f, 80.0f) *
        config.max_delay_compensation_percent / 100.0f * 1.5f;
    expect(horizontal_offset_p95 <= maximum_world_forecast + 0.01f &&
               horizontal_second_difference_p95 <= 0.30f,
           "40 ms 控制延迟不得同步放大额外 prediction 时域，X 独立偏移 P95=" +
               std::to_string(horizontal_offset_p95) +
               "，二阶 P95=" +
               std::to_string(horizontal_second_difference_p95));
    std::cout << "HISTORICAL relative_second30=" <<
        (coherent_control_second_difference_p95 <= legacy_control_second_difference_p95 * 0.70f) << '\n';
    expect(coherent_control_second_difference_p95 <= 0.30f &&
               horizontal_command_state_changes <= 65 &&
               longest_horizontal_stop_frames <= 8,
           "10帧反馈下必须保持绝对控制平滑和及时命令，历史/当前目标二阶P95=" +
               std::to_string(legacy_control_second_difference_p95) + "/" +
               std::to_string(coherent_control_second_difference_p95) +
               "，命令启停切换=" +
               std::to_string(horizontal_command_state_changes) +
               "，最长停发=" +
               std::to_string(longest_horizontal_stop_frames));
}

void test_long_delay_prediction_distributes_horizontal_hold_command() {
    constexpr int kActuationDelayFrames = 10;
    constexpr int kFrameCount = 1800;
    constexpr int kSettledFrame = 600;
    // Run 20260811-023032 的命令反馈回归得到约 0.433 px/count、
    // -0.97 px/frame 世界位移。闭环平均只需约 -2.24 counts/frame；
    // 若观察器跟随延迟后的 -4~-6 counts 脉冲，就会形成 18~24 帧停发。
    constexpr float kCameraResponse = 0.173f;
    constexpr float kWorldStep = -0.97f;
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.40f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 12.0f;
    config.acquisition_range_percent = 100.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 40.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = true;
    config.max_prediction_horizon_ms = 16.0f;
    Aim aim(config);

    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    std::array<int, kActuationDelayFrames> delayed_commands{};
    float world_target_x = -12.0f;
    float camera_x = 0.0f;    FixtureBackground fixture_background;
    int active_frames = 0;
    int current_stop_frames = 0;
    int longest_stop_frames = 0;
    int nonzero_frames = 0;
    int public_direction_violations = 0;
    float command_sum = 0.0f;
    float nonzero_command_sum = 0.0f;
    float public_error_abs_sum = 0.0f;
    int public_error_samples = 0;

    for (int index = 0; index < kFrameCount; ++index) {
        const int delay_slot = index % kActuationDelayFrames;
        camera_x += delayed_commands[delay_slot] /
            config.counts_per_pixel_x * kCameraResponse;
        delayed_commands[delay_slot] = 0;
        world_target_x += kWorldStep;

        const float animation_x = 0.35f * std::sin(index * 0.73f);
        const float animation_width =
            40.0f + 3.0f * std::sin(index * 0.51f);
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(
                static_cast<long long>(index * 1000000.0f / 240.0f)));
        frame.control_at = frame.captured_at + std::chrono::milliseconds(1);
        frame.lock_active = true;
        frame.detections = {body_box(
            160.0f + world_target_x - camera_x + animation_x,
            160.0f, animation_width, 80.0f)};
        fixture_background.observe(frame, camera_x);        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "实测长延迟 prediction 回归必须逐帧保留合法目标");
        if (!result.has_target) continue;

        const int command_x = result.has_command
            ? result.command.dx_counts : 0;
        if (result.has_command) {
            delayed_commands[delay_slot] = command_x;
        }
        if (index < kSettledFrame || !result.target.lead_active) continue;

        ++active_frames;
        command_sum += static_cast<float>(command_x);
        const float public_error_x =
            result.target.aim_x - frame.control_center_x;
        public_error_abs_sum += std::fabs(public_error_x);
        ++public_error_samples;
        const float hold_band = std::max(
            2.0f, config.deadzone_pixels * 1.5f);
        if (std::fabs(public_error_x) > hold_band &&
            command_x * public_error_x <= 0.0f) {
            ++public_direction_violations;
        }
        if (command_x == 0) {
            ++current_stop_frames;
            longest_stop_frames = std::max(
                longest_stop_frames, current_stop_frames);
        } else {
            current_stop_frames = 0;
            ++nonzero_frames;
            nonzero_command_sum += static_cast<float>(command_x);
        }
    }

    expect(active_frames >= 1000 && nonzero_frames > 0,
           "实测长延迟 prediction 回归必须覆盖稳定活动窗口");
    const float mean_command = command_sum /
        static_cast<float>(active_frames);
    const float mean_nonzero_command = nonzero_command_sum /
        static_cast<float>(nonzero_frames);
    const float mean_public_error = public_error_abs_sum /
        static_cast<float>(public_error_samples);
    expect(longest_stop_frames <= 8 &&
               mean_command < -1.75f && mean_command > -2.75f &&
               mean_nonzero_command > -3.25f &&
               mean_public_error <= 3.0f &&
               public_direction_violations == 0,
           "长延迟世界维持量不得退化为高幅脉冲和长停发，最长停发=" +
               std::to_string(longest_stop_frames) +
               "，平均命令=" + std::to_string(mean_command) +
               "，非零平均=" + std::to_string(mean_nonzero_command) +
               "，公开最终点平均误差=" +
               std::to_string(mean_public_error) +
               "，公开最终点方向违规=" +
               std::to_string(public_direction_violations));
}

void test_real_cadence_prediction_closes_public_point_error() {
    constexpr int kFrameCount = 900;
    constexpr int kSettledFrame = 300;
    // Run 20260811-145413 的 5347 个样本覆盖 78.17 秒，真实控制节奏约
    // 68.4 Hz；40 ms 在该节奏下约为 3 帧，而不是 240 Hz 回归的 10 帧。
    constexpr int kFrameIntervalMicroseconds = 14620;
    constexpr float kCameraResponse = 0.173f;
    constexpr float kWorldStep = -0.97f;
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.40f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 12.0f;
    config.acquisition_range_percent = 100.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 40.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = true;
    config.max_prediction_horizon_ms = 16.0f;
    Aim aim(config);

    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    std::vector<std::pair<std::chrono::steady_clock::time_point, int>> delayed_commands;
    std::size_t next_applied_command = 0;
    float world_target_x = -12.0f;
    float camera_x = 0.0f;    FixtureBackground fixture_background;
    int active_frames = 0;
    int current_stop_frames = 0;
    int longest_stop_frames = 0;
    int direction_violations = 0;
    float public_error_abs_sum = 0.0f;
    float command_sum = 0.0f;

    for (int index = 0; index < kFrameCount; ++index) {
        const auto observed_at = base + std::chrono::microseconds(
            static_cast<long long>(index) * kFrameIntervalMicroseconds);
        while (next_applied_command < delayed_commands.size() &&
               delayed_commands[next_applied_command].first <= observed_at) {
            camera_x += delayed_commands[next_applied_command].second /
                config.counts_per_pixel_x * kCameraResponse;
            ++next_applied_command;
        }
        world_target_x += kWorldStep;

        const float animation_x = 0.35f * std::sin(index * 0.73f);
        const float animation_width =
            40.0f + 3.0f * std::sin(index * 0.51f);
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(
                static_cast<long long>(index) *
                kFrameIntervalMicroseconds));
        frame.control_at = frame.captured_at + std::chrono::milliseconds(1);
        frame.lock_active = true;
        frame.detections = {body_box(
            160.0f + world_target_x - camera_x + animation_x,
            160.0f, animation_width, 80.0f)};
        fixture_background.observe(frame, camera_x);        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "真实采样节奏 prediction 回归必须逐帧保留合法目标");
        if (!result.has_target) continue;

        const int command_x = result.has_command
            ? result.command.dx_counts : 0;
        if (result.has_command) {
            expect(aim.record_backend_completed_command(
                       frame.sequence, frame.control_at,
                       result.command.dx_counts, result.command.dy_counts),
                   "68Hz闭环必须回执实际请求，40ms相机作用与软件完成分开");
            delayed_commands.emplace_back(
                frame.control_at + std::chrono::milliseconds(40), command_x);
        }
        if (index < kSettledFrame || !result.target.lead_active) continue;

        ++active_frames;
        command_sum += static_cast<float>(command_x);
        const float public_error_x =
            result.target.aim_x - frame.control_center_x;
        public_error_abs_sum += std::fabs(public_error_x);
        const float hold_band = std::max(
            2.0f, config.deadzone_pixels * 1.5f);
        if (std::fabs(public_error_x) > hold_band &&
            command_x * public_error_x <= 0.0f) {
            ++direction_violations;
        }
        if (command_x == 0) {
            ++current_stop_frames;
            longest_stop_frames = std::max(
                longest_stop_frames, current_stop_frames);
        } else {
            current_stop_frames = 0;
        }
    }

    expect(active_frames >= 500,
           "真实采样节奏回归必须覆盖稳定 prediction 活动窗口");
    const float mean_public_error = public_error_abs_sum /
        static_cast<float>(active_frames);
    const float mean_command = command_sum /
        static_cast<float>(active_frames);
    expect(mean_public_error <= 1.20f &&
               mean_command < -1.75f && mean_command > -2.75f &&
               longest_stop_frames <= 8 &&
               direction_violations == 0,
           "真实 68.4 Hz/40 ms 闭环必须贴合公开 prediction 点，平均误差=" +
               std::to_string(mean_public_error) +
               "，平均命令=" + std::to_string(mean_command) +
               "，最长停发=" + std::to_string(longest_stop_frames) +
               "，方向违规=" + std::to_string(direction_violations));
}

void test_variable_real_cadence_prediction_closes_public_point_error(bool animate = true) {
    constexpr int kFrameCount = 900;
    constexpr int kSettledFrame = 300;
    // 最新真实 Run 约 119 Hz，单帧间隔会跨越 8 ms 门槛。固定世界速度
    // 下交替 7.2～10.4 ms，验证低频同源前馈的有限幅度校正在边界节奏下
    // 仍能收敛，且不引入停发或错向命令。均值 8.4 ms 同时覆盖上一轮
    // 107.1 Hz 边界。
    constexpr std::array<int, 8> kFrameIntervalsMicroseconds{
        7200, 10400, 7600, 8400, 7900, 9000, 7500, 9200};
    constexpr float kWorldVelocityPixelsPerSecond = -96.43f;
    constexpr float kCameraResponse = 0.173f;
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.40f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 12.0f;
    config.acquisition_range_percent = 100.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 40.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = true;
    config.max_prediction_horizon_ms = 16.0f;
    Aim aim(config);

    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    // 变周期回放必须按真实时间施加40ms作用延迟，不能把四帧误当40ms。
    // 后端完成仅确认软件请求；相机作用仍在之后的独立时刻发生。
    std::vector<std::pair<std::chrono::steady_clock::time_point, int>> delayed_commands;
    std::size_t next_applied_command = 0;
    std::chrono::microseconds elapsed{};
    float world_target_x = -12.0f;
    float camera_x = 0.0f;    FixtureBackground fixture_background;
    int active_frames = 0;
    int current_stop_frames = 0;
    int longest_stop_frames = 0;
    int direction_violations = 0;
    float public_error_abs_sum = 0.0f;
    float command_sum = 0.0f;
    int zero_position_residual_frames = 0;
    int accepted_residual_frames = 0;
    int residual_budget_violations = 0;
    int residual_conservation_violations = 0;
    double requested_residual_sum = 0.0;
    double accepted_residual_sum = 0.0;

    for (int index = 0; index < kFrameCount; ++index) {
        const int interval_us = kFrameIntervalsMicroseconds[
            static_cast<std::size_t>(index) %
            kFrameIntervalsMicroseconds.size()];
        if (index > 0) elapsed += std::chrono::microseconds(interval_us);
        const auto observed_at = base + elapsed;
        while (next_applied_command < delayed_commands.size() &&
               delayed_commands[next_applied_command].first <= observed_at) {
            camera_x += delayed_commands[next_applied_command].second /
                config.counts_per_pixel_x * kCameraResponse;
            ++next_applied_command;
        }
        world_target_x += kWorldVelocityPixelsPerSecond *
            static_cast<float>(interval_us) / 1000000.0f;

        const float animation_x = animate ? 0.35f * std::sin(index * 0.73f) : 0.0f;
        const float animation_width =
            40.0f + (animate ? 3.0f * std::sin(index * 0.51f) : 0.0f);
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + elapsed);
        frame.control_at = frame.captured_at + std::chrono::milliseconds(1);
        frame.lock_active = true;
        frame.detections = {body_box(
            160.0f + world_target_x - camera_x + animation_x,
            160.0f, animation_width, 80.0f)};
        fixture_background.observe(frame, camera_x);        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "119 Hz 变周期 prediction 回归必须逐帧保留合法目标");
        if (!result.has_target) continue;

        const int command_x = result.has_command
            ? result.command.dx_counts : 0;
        if (result.has_command) {
            expect(aim.record_backend_completed_command(
                       frame.sequence, frame.control_at,
                       result.command.dx_counts, result.command.dy_counts),
                   "119Hz闭环必须回执本分支实际请求，回执不代表相机已生效");
            delayed_commands.emplace_back(
                frame.control_at + std::chrono::milliseconds(40), command_x);
        }
        if (index < kSettledFrame || !result.target.lead_active) continue;

        // 只观察执行P及其滤波尾项均已归零、动态R完整落在M预算内的样本。
        // 排除闭合导数扣减后，源位置积分仍可补偿模型失配，实际PI不能随P资格消失。
        constexpr float kRoleTolerance = 0.0001f;
        const auto& control = result.control;
        const float residual_request = control.filtered_integral_x_counts;
        const float position_tail = control.pre_eligibility_filtered_x_counts - residual_request;
        const float maintenance = control.modelled_response_x_counts;
        if (control.residual_background_role_x &&
            std::fabs(control.execution_proportional_x_counts) <= kRoleTolerance &&
            std::fabs(position_tail) <= kRoleTolerance &&
            (result.target.aim_x - frame.control_center_x) *
                control.error_derivative_x_source_pixels_per_second >= 0.0f &&
            std::fabs(residual_request) > kRoleTolerance &&
            residual_request * maintenance > 0.0f &&
            std::fabs(residual_request) < std::fabs(maintenance) &&
            std::fabs(maintenance) + std::fabs(residual_request) < config.max_counts_per_frame) {
            ++zero_position_residual_frames;
            const float accepted_residual = control.shaped_x_counts - maintenance;
            if (accepted_residual * residual_request > 0.0f) ++accepted_residual_frames;
            if (std::fabs(accepted_residual) > std::fabs(maintenance) + kRoleTolerance)
                ++residual_budget_violations;
            if (std::fabs(accepted_residual - residual_request) > kRoleTolerance)
                ++residual_conservation_violations;
            requested_residual_sum += residual_request;
            accepted_residual_sum += accepted_residual;
        }

        ++active_frames;
        command_sum += static_cast<float>(command_x);
        const float public_error_x =
            result.target.aim_x - frame.control_center_x;
        public_error_abs_sum += std::fabs(public_error_x);
        const float hold_band = std::max(
            2.0f, config.deadzone_pixels * 1.5f);
        if (std::fabs(public_error_x) > hold_band &&
            command_x * public_error_x <= 0.0f) {
            ++direction_violations;
        }
        if (command_x == 0) {
            ++current_stop_frames;
            longest_stop_frames = std::max(
                longest_stop_frames, current_stop_frames);
        } else {
            current_stop_frames = 0;
        }
    }

    // 动画可使执行P持续非零；用同配置、同节奏的刚体分支保证角色窗口非空。
    // 两分支都检查实际出现的角色窗口，原动画的全部性能门仍保留。
    expect((animate || zero_position_residual_frames > 0) &&
               accepted_residual_frames == zero_position_residual_frames &&
               residual_budget_violations == 0 &&
               residual_conservation_violations == 0 &&
               std::fabs(accepted_residual_sum - requested_residual_sum) <=
                   0.0001 * zero_position_residual_frames,
           "119Hz执行P归零时，预算内动态R必须实际进入shaped-M并保持份额守恒，样本/接受/超预算/失配=" +
               std::to_string(zero_position_residual_frames) + "/" +
               std::to_string(accepted_residual_frames) + "/" +
               std::to_string(residual_budget_violations) + "/" +
               std::to_string(residual_conservation_violations) + "，请求/接受总量=" +
               std::to_string(requested_residual_sum) + "/" +
               std::to_string(accepted_residual_sum));
    expect(active_frames >= 500,
           "119 Hz 变周期回归必须覆盖稳定 prediction 活动窗口");
    const float mean_public_error = public_error_abs_sum /
        static_cast<float>(active_frames);
    const float mean_command = command_sum /
        static_cast<float>(active_frames);
    expect(mean_public_error <= 1.00f &&
               mean_command < -1.45f && mean_command > -2.35f &&
               longest_stop_frames <= 8 &&
               direction_violations == 0,
           "真实 119 Hz 变周期/40 ms 闭环必须由当前 Track base 驱动"
           " prediction，并保持方向、停发与 1 px 平均误差边界，平均误差=" +
               std::to_string(mean_public_error) +
               "，平均命令=" + std::to_string(mean_command) +
               "，最长停发=" + std::to_string(longest_stop_frames) +
               "，方向违规=" + std::to_string(direction_violations));
}

void test_prediction_lead_is_stable_across_bursty_frame_intervals() {
    constexpr std::array<int, 8> kFrameIntervalsMicroseconds{
        4167, 4167, 1000, 7334, 4167, 1500, 6834, 4167};
    constexpr int kActuationDelayFrames = 4;
    constexpr float kWorldVelocityPixelsPerSecond = -600.0f;
    constexpr float kCameraResponse = 0.18f;
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.40f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 12.0f;
    config.acquisition_range_percent = 100.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 16.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = true;
    config.prediction_establishment_ms = 150.0f;
    Aim aim(config);

    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    std::array<int, kActuationDelayFrames> delayed_commands{};
    std::chrono::microseconds elapsed{};
    float world_target_x = -12.0f;
    float camera_x = 0.0f;    FixtureBackground fixture_background;
    float previous_lead_x = 0.0f;
    bool previous_lead_valid = false;
    int active_frames = 0;
    int base_outside_frames = 0;
    int final_outside_frames = 0;
    std::vector<float> lead_distances;
    std::vector<float> lead_steps;

    for (int index = 0; index < 1200; ++index) {
        const int interval_us = kFrameIntervalsMicroseconds[
            static_cast<std::size_t>(index) %
            kFrameIntervalsMicroseconds.size()];
        elapsed += std::chrono::microseconds(interval_us);
        const float delta_seconds =
            static_cast<float>(interval_us) / 1000000.0f;
        const int delay_slot = index % kActuationDelayFrames;
        camera_x += delayed_commands[delay_slot] /
            config.counts_per_pixel_x * kCameraResponse;
        delayed_commands[delay_slot] = 0;
        world_target_x += kWorldVelocityPixelsPerSecond * delta_seconds;

        const float animation_x = 0.35f * std::sin(index * 0.73f);
        const float animation_width =
            40.0f + 3.0f * std::sin(index * 0.51f);
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1), base + elapsed);
        frame.control_at = frame.captured_at + std::chrono::milliseconds(1);
        frame.lock_active = true;
        frame.detections = {body_box(
            160.0f + world_target_x - camera_x + animation_x,
            160.0f, animation_width, 80.0f)};
        fixture_background.observe(frame, camera_x);        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "突发帧间隔 prediction 回归必须逐帧保留合法目标");
        if (!result.has_target) continue;

        if (result.has_command) {
            delayed_commands[delay_slot] = result.command.dx_counts;
        }
        const bool base_inside =
            result.target.base_aim_x >= result.target.x1 &&
            result.target.base_aim_x <= result.target.x2 &&
            result.target.base_aim_y >= result.target.y1 &&
            result.target.base_aim_y <= result.target.y2;
        if (!base_inside) ++base_outside_frames;
        if (result.target.aim_x < result.target.x1 ||
            result.target.aim_x > result.target.x2 ||
            result.target.aim_y < result.target.y1 ||
            result.target.aim_y > result.target.y2) {
            ++final_outside_frames;
        }
        if (index >= 500 && result.target.lead_active) {
            ++active_frames;
            const float prediction_offset_x = result.target.aim_x -
                result.target.base_aim_x;
            // 最终预测点是用户实际观察且控制器实际消费的量。延迟抵消属于
            // 合成过程，回归必须直接限制最终点相对基础点的独立偏移，而不能
            // 只验证某个中间世界前探量。
            lead_distances.push_back(-prediction_offset_x);
            if (previous_lead_valid) {
                lead_steps.push_back(std::fabs(
                    prediction_offset_x - previous_lead_x));
            }
            previous_lead_x = prediction_offset_x;
            previous_lead_valid = true;
        } else {
            previous_lead_valid = false;
        }
    }

    std::sort(lead_distances.begin(), lead_distances.end());
    std::sort(lead_steps.begin(), lead_steps.end());
    const auto percentile = [](const std::vector<float>& values,
                               float fraction) {
        if (values.empty()) return 0.0f;
        const std::size_t index = std::min(
            values.size() - 1,
            static_cast<std::size_t>(values.size() * fraction));
        return values[index];
    };
    const float lead_p50 = percentile(lead_distances, 0.50f);
    const float lead_step_p95 = percentile(lead_steps, 0.95f);
    const float lead_step_p99 = percentile(lead_steps, 0.99f);

    expect(active_frames >= 650 && lead_p50 >= 8.0f,
           "突发帧间隔下仍须保持可见 MoveLeft 提前量，活动帧=" +
               std::to_string(active_frames) + "，提前 P50=" +
               std::to_string(lead_p50));
    expect(lead_step_p95 <= 1.10f && lead_step_p99 <= 1.50f,
           "恒定世界速度不能因 NDI 突发帧间隔改变 prediction 距离，阶跃 P95/P99=" +
               std::to_string(lead_step_p95) + "/" +
               std::to_string(lead_step_p99));
    expect(base_outside_frames == 0,
           "突发帧间隔下基础点仍必须保持框内，基础出框=" +
               std::to_string(base_outside_frames) + "，预测出框=" +
               std::to_string(final_outside_frames));
}

void test_prediction_pullback_hold_releases_after_real_reversal() {
    constexpr int kActuationDelayFrames = 4;
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.40f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 12.0f;
    config.acquisition_range_percent = 100.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 16.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = true;
    config.prediction_establishment_ms = 150.0f;
    Aim aim(config);

    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    std::array<int, kActuationDelayFrames> delayed_commands{};
    float world_target_x = 12.0f;
    float camera_x = 0.0f;    FixtureBackground fixture_background;
    float maximum_stop_base_error = 0.0f;
    float maximum_stop_public_error = 0.0f;
    float maximum_stop_offset = 0.0f;
    int stop_samples = 0;
    float previous_offset_x = 0.0f;
    float previous_offset_y = 0.0f;
    auto previous_at = std::chrono::steady_clock::time_point{};
    int first_real_reverse_command = -1;
    int reverse_lead_frames = 0;

    for (int index = 0; index < 900; ++index) {
        const int delay_slot = index % kActuationDelayFrames;
        camera_x += delayed_commands[delay_slot] /
            config.counts_per_pixel_x * 0.18f;
        delayed_commands[delay_slot] = 0;
        if (index < 500) {
            world_target_x += 0.65f;
        } else if (index >= 580) {
            world_target_x -= 0.65f;
        }

        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(
                static_cast<long long>(index * 1000000.0f / 240.0f)));
        frame.control_at = frame.captured_at + std::chrono::milliseconds(1);
        frame.lock_active = true;
        frame.detections = {
            body(160.0f + world_target_x - camera_x, 160.0f)};
        fixture_background.observe(frame, camera_x);        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "prediction 真实反向回归必须逐帧保留合法目标");
        if (!result.has_target) continue;

        const int command_x = result.has_command
            ? result.command.dx_counts : 0;
        if (result.has_command) {
            delayed_commands[delay_slot] = command_x;
        }
        expect(std::hypot(static_cast<float>(result.command.dx_counts),
                          static_cast<float>(result.command.dy_counts)) <=
                   config.max_counts_per_frame + 0.001f,
               "停止/反向回归必须保持原二维命令上限");
        const float offset_x = result.target.aim_x - result.target.base_aim_x;
        const float offset_y = result.target.aim_y - result.target.base_aim_y;
        expect(std::isfinite(offset_x) && std::isfinite(offset_y) &&
                   std::isfinite(result.target.base_aim_x) &&
                   std::isfinite(result.target.aim_x),
               "停止回归公开点和偏移必须有限");
        if (index >= 500 && index < 580 && previous_at !=
                std::chrono::steady_clock::time_point{}) {
            const float dt = std::chrono::duration<float>(
                frame.captured_at - previous_at).count();
            const float diagonal = std::hypot(result.target.x2 - result.target.x1,
                                              result.target.y2 - result.target.y1);
            expect(std::hypot(offset_x - previous_offset_x,
                              offset_y - previous_offset_y) <=
                       diagonal * 1.5f * dt + 0.001f,
                   "停止回位不能绕过原1.5对角线/秒预测偏移slew");
        }
        previous_offset_x = offset_x;
        previous_offset_y = offset_y;
        previous_at = frame.captured_at;
        if (index >= 520 && index < 580) {
            ++stop_samples;
            maximum_stop_base_error = std::max(maximum_stop_base_error,
                std::fabs(result.target.base_aim_x - frame.control_center_x));
            maximum_stop_public_error = std::max(maximum_stop_public_error,
                std::fabs(result.target.aim_x - frame.control_center_x));
            maximum_stop_offset = std::max(maximum_stop_offset, std::fabs(offset_x));
        }
        if (index >= 580 && command_x < 0 &&
            first_real_reverse_command < 0) {
            first_real_reverse_command = index;
        }
        if (index >= 650 && result.target.lead_active &&
            result.target.lead_x < -0.25f) {
            ++reverse_lead_frames;
        }
    }

    const float stop_tolerance = 2.0f * config.deadzone_pixels;
    expect(stop_samples == 60 && maximum_stop_base_error <= stop_tolerance &&
               maximum_stop_public_error <= stop_tolerance &&
               maximum_stop_offset <= stop_tolerance,
           "原停止观察窗必须回到当前基础点并收回公开预测偏移，base/public/offset=" +
               std::to_string(maximum_stop_base_error) + "/" +
               std::to_string(maximum_stop_public_error) + "/" +
               std::to_string(maximum_stop_offset));
    expect(first_real_reverse_command >= 580 &&
               first_real_reverse_command <= 720,
           "目标真实反向并越过接管距离后必须解除逐轴停发保持，首次反向命令帧=" +
               std::to_string(first_real_reverse_command));
    expect(reverse_lead_frames >= 80,
           "真实反向稳定后 prediction 必须按新世界方向重新建立，反向提前帧=" +
               std::to_string(reverse_lead_frames));
}


void test_delayed_tracking_distributes_general_x_without_touching_y() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.smoothing = 1.0f;
    config.counts_per_pixel_x = 0.10f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 14.0f;
    config.acquisition_range_percent = 150.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = false;
    Aim aim(config);
    auto control_at =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    std::uint64_t sequence = 1;

    struct Phase {
        float shaped_sum = 0.0f;
        int command_sum = 0;
        int nonzero_commands = 0;
        int opposite_commands = 0;
        int nonzero_y_commands = 0;
        bool all_requests_subcount = true;
    };
    const auto run_phase = [&](float control_center_x, float direction) {
        Phase phase;
        for (int index = 0; index < 80; ++index) {
            AimFrame frame = make_frame(sequence++, control_at);
            control_at += std::chrono::microseconds(4167);
            frame.control_at = frame.captured_at +
                std::chrono::milliseconds(1);
            frame.control_center_x = control_center_x;
            frame.control_center_y = 160.0f;
            frame.lock_active = true;
            frame.detections = {body(160.0f, 172.0f)};
            const AimResult result = aim.process(frame);
            expect(result.status == AimStatus::SUCCESS && result.has_target &&
                       result.control.evaluated,
                   "tracking 亚计数量化回归必须逐帧经公开 Aim seam 求值");
            if (!result.has_target || !result.control.evaluated) continue;

            const float shaped_x = result.control.shaped_x_counts;
            const int command_x = result.has_command
                ? result.command.dx_counts : 0;
            const int command_y = result.has_command
                ? result.command.dy_counts : 0;
            if (std::fabs(shaped_x) > 0.001f) {
                phase.shaped_sum += shaped_x;
                phase.command_sum += command_x;
                phase.all_requests_subcount =
                    phase.all_requests_subcount &&
                    std::fabs(shaped_x) < 0.5f;
            }
            if (command_x != 0) ++phase.nonzero_commands;
            if (command_x * direction < 0.0f) ++phase.opposite_commands;
            if (command_y != 0) ++phase.nonzero_y_commands;
            if (result.has_command) {
                expect(aim.record_backend_completed_command(
                           frame.sequence,
                           frame.control_at + std::chrono::microseconds(100),
                           result.command.dx_counts,
                           result.command.dy_counts),
                       "tracking 亚计数量化回归必须写回同序列整数完成命令");
            }
        }
        return phase;
    };

    const Phase positive = run_phase(159.0f, 1.0f);
    const Phase negative = run_phase(161.0f, -1.0f);
    expect(std::isfinite(positive.shaped_sum) && std::isfinite(negative.shaped_sum) &&
               positive.nonzero_commands > 0 &&
               negative.nonzero_commands > 0 &&
               positive.opposite_commands == 0 &&
               negative.opposite_commands == 0 &&
               positive.nonzero_y_commands == 0 &&
               negative.nonzero_y_commands == 0 &&
               std::fabs(positive.shaped_sum - positive.command_sum) < 0.5f &&
               std::fabs(negative.shaped_sum - negative.command_sum) < 0.5f,
           "prediction-off tracking 的同向 X 请求必须按最近整数跨帧"
           "分摊，换向不得继承旧向整数命令，且 Y 必须逐帧保持零；"
           "正向请求/命令/脉冲/反向/Y=" +
               std::to_string(positive.shaped_sum) + "/" +
               std::to_string(positive.command_sum) + "/" +
               std::to_string(positive.nonzero_commands) + "/" +
               std::to_string(positive.opposite_commands) + "/" +
               std::to_string(positive.nonzero_y_commands) +
               "，负向=" + std::to_string(negative.shaped_sum) + "/" +
               std::to_string(negative.command_sum) + "/" +
               std::to_string(negative.nonzero_commands) + "/" +
               std::to_string(negative.opposite_commands) + "/" +
               std::to_string(negative.nonzero_y_commands));

    for (int index = 0; index < 4; ++index) {
        AimFrame frame = make_frame(sequence++, control_at);
        control_at += std::chrono::microseconds(4167);
        frame.control_at = frame.captured_at +
            std::chrono::milliseconds(1);
        frame.control_center_x = 160.0f;
        frame.control_center_y = 160.0f;
        frame.lock_active = true;
        frame.detections = {body(160.0f, 172.0f)};
        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target &&
                   !result.has_command &&
                   std::fabs(
                       result.control.residual_before_quantization_x_counts) <
                       0.001f,
               "tracking X 到达零误差后必须立即清空量化残余，不能形成"
               "静态周期 1-count 命令");
    }
}


void test_two_axis_command_reversal_passes_through_zero() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.45f;
    config.counts_per_pixel_x = 0.40f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 12.0f;
    config.acquisition_range_percent = 100.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 16.0f;
    config.max_delay_compensation_percent = 15.0f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    int previous_x = 0;
    int previous_y = 0;
    int tested_frames = 0;
    for (int index = 0; index < 600; ++index) {
        const float x = 160.0f + 18.0f * std::sin(index * 0.37f) +
            6.0f * std::sin(index * 1.13f);
        const float y = 172.0f + 10.0f * std::sin(index * 0.23f);
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(
                static_cast<long long>(index * 1000000.0f / 240.0f)));
        frame.control_at = frame.captured_at + std::chrono::milliseconds(1);
        frame.lock_active = true;
        frame.detections = {body(x, y)};
        const AimResult result = aim.process(frame);
        const int current_x = result.has_command
            ? result.command.dx_counts : 0;
        const int current_y = result.has_command
            ? result.command.dy_counts : 0;
        if (index > 20) {
            ++tested_frames;
            // 连续请求可以在相邻采样间跨零；整数输出不额外插入停发帧。
            // 必须跟随本帧已整形的方向，不能由旧量化余数生成反向命令。
            expect(std::isfinite(result.control.shaped_x_counts) &&
                       (current_x == 0 ||
                        static_cast<float>(current_x) * result.control.shaped_x_counts > 0.0f) &&
                       std::hypot(static_cast<float>(current_x), static_cast<float>(current_y)) <=
                           config.max_counts_per_frame + 0.001f,
                   "水平采样跨零仍须遵守当前浮点请求方向和二维物理上限");
            expect(previous_y * current_y >= 0,
                   "二维整形后的垂直命令换向必须先经过零，前值=" +
                       std::to_string(previous_y) + "，当前=" +
                       std::to_string(current_y));
        }
        previous_x = current_x;
        previous_y = current_y;
    }
    expect(tested_frames > 0, "二维单轴反转回归必须实际处理稳定轨迹帧");
}

void test_integral_releases_on_reversal_and_static_settle() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.75f;
    config.smoothing = 0.50f;
    config.counts_per_pixel_x = 0.40f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 12.0f;
    config.acquisition_range_percent = 100.0f;
    config.max_center_distance = 1.0f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    float target_error = 18.0f;
    int first_reverse_command_frame = -1;
    int previous_settle_sign = 0;
    int settle_reversals = 0;

    for (int index = 0; index < 180; ++index) {
        if (index < 80) {
            target_error += 0.75f;
        } else if (index < 100) {
            target_error -= 2.0f;
        }
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(
                static_cast<long long>(index * 1000000.0f / 240.0f)));
        frame.lock_active = true;
        frame.detections = {body(160.0f + target_error, 160.0f)};
        const AimResult result = aim.process(frame);
        if (!result.has_command) continue;
        target_error -= result.command.dx_counts /
            config.counts_per_pixel_x * 0.85f;
        if (index >= 80 && result.command.dx_counts < 0 &&
            first_reverse_command_frame < 0) {
            first_reverse_command_frame = index;
        }
        // 仅Y输出或X零请求不构成X反向；保留上次非零X方向。
        if (index >= 120 && result.command.dx_counts != 0) {
            const int sign = result.command.dx_counts < 0 ? -1 : 1;
            if (previous_settle_sign != 0 && sign != previous_settle_sign) {
                ++settle_reversals;
            }
            previous_settle_sign = sign;
        }
    }

    expect(first_reverse_command_frame >= 80 &&
               first_reverse_command_frame <= 86,
           "目标反向时积分必须立即释放，不能延迟反向命令");
    expect(std::fabs(target_error) <= 2.5f && settle_reversals <= 2,
           "静止归位后积分不得形成持续往返，误差=" +
               std::to_string(target_error) + "，反转=" +
               std::to_string(settle_reversals));
}

void test_quantization_residual_cannot_reverse_after_crossing() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.smoothing = 0.35f;
    config.counts_per_pixel_x = 0.50f;
    config.counts_per_pixel_y = 0.50f;
    config.max_counts_per_frame = 50.0f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);

    for (int index = 0; index < 50; ++index) {
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::milliseconds(index * 10));
        frame.detections = {body(120.0f + index * 2.0f, 160.0f)};
        const AimResult result = aim.process(frame);
        if (!result.has_command) continue;
        const float error_x = result.target.aim_x - frame.control_center_x;
        const float error_y = result.target.aim_y - frame.control_center_y;
        const float dot = result.command.dx_counts * error_x +
                          result.command.dy_counts * error_y;
        expect(dot > 0.0f || std::hypot(error_x, error_y) <=
                                  config.deadzone_pixels,
               "目标穿越准星后，上一方向的量化残余不得生成反向整数命令");
    }
}

void test_tracking_public_point_stays_on_base_feature() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.35f;
    config.counts_per_pixel_x = 0.40f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 12.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 16.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.body_aim_height_ratio = 0.50f;
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    Aim aim(config);
    const auto is_base_only = [](const AimResult& result) {
        return result.has_target &&
            !result.target.delay_compensation_active &&
            std::fabs(result.target.delay_compensation_x) < 0.001f &&
            std::fabs(result.target.delay_compensation_y) < 0.001f &&
            std::fabs(result.target.aim_x - result.target.base_aim_x) <
                0.001f &&
            std::fabs(result.target.aim_y - result.target.base_aim_y) <
                0.001f &&
            result.target.aim_x >= result.target.x1 &&
            result.target.aim_x <= result.target.x2 &&
            result.target.aim_y >= result.target.y1 &&
            result.target.aim_y <= result.target.y2;
    };

    // 先建立向左的连续控制，再以约 100 px/s 向右回穿。该序列曾让
    // 闭环命令响应模型把公有瞄点推到基础点另一侧；现在逐帧验证追踪态
    // 只公开框内视觉特征，控制器内部状态不得改写目标几何。
    for (int index = 0; index < 40; ++index) {
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::milliseconds(index * 10));
        frame.lock_active = true;
        frame.detections = {body(140.0f - index * 0.5f, 160.0f)};
        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && is_base_only(result),
               "追踪基础特征回归的建立阶段必须逐帧保持框内基础点");
    }

    for (int index = 0; index < 19; ++index) {
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 41),
            base + std::chrono::milliseconds((index + 40) * 10));
        frame.lock_active = true;
        frame.detections = {body(140.0f + (index + 1), 160.0f)};
        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && is_base_only(result),
               "追踪基础特征回归的回穿阶段必须逐帧保持框内基础点");
    }

    AimFrame crossed = make_frame(60, base + std::chrono::milliseconds(590));
    crossed.lock_active = true;
    crossed.detections = {body(159.8f, 160.0f)};
    const AimResult result = aim.process(crossed);
    const float final_error = result.target.aim_x -
        crossed.control_center_x;
    const float hold_band = std::max(2.0f, config.deadzone_pixels * 1.5f);
    expect(result.status == AimStatus::SUCCESS && is_base_only(result),
           "追踪基础特征回归必须先建立有效框内目标");
    if (result.has_command && std::fabs(final_error) > hold_band) {
        expect(result.command.dx_counts * final_error >= 0.0f,
               "连续 PI 的整数命令不得背离框内基础瞄点");
    }

    // 基础视觉特征可以随观测短暂过线再返回；全过程的最终点必须严格
    // 等于基础点，不得由命令库存、响应模型或反向门另行改写。
    const std::array<float, 12> transient_positions{
        166.0f, 166.0f, 156.7f, 157.0f, 157.0f, 157.0f,
        157.0f, 157.0f, 157.0f, 157.0f, 157.0f, 157.0f};
    bool observed_base_overshoot = false;
    bool observed_returned_base = false;
    float maximum_transient_base_error = -1000.0f;
    float minimum_returned_base_error = 1000.0f;
    float returned_final_error = 0.0f;
    std::string transient_trace;
    for (std::size_t offset = 0; offset < transient_positions.size();
         ++offset) {
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(61 + offset),
            base + std::chrono::milliseconds(
                600 + static_cast<int>(offset) * 10));
        frame.lock_active = true;
        frame.detections = {body(transient_positions[offset], 160.0f)};
        const AimResult transient = aim.process(frame);
        expect(is_base_only(transient),
               "基础点过线瞬态仍必须保持追踪公有点与框内基础特征一致");
        const float transient_base_error = transient.target.base_aim_x -
            frame.control_center_x;
        const float transient_final_error =
            transient.target.delay_compensated_aim_x -
            frame.control_center_x;
        const float transient_final_error_y =
            transient.target.delay_compensated_aim_y -
            frame.control_center_y;
        if (transient.has_command && std::hypot(
                transient_final_error, transient_final_error_y) > hold_band) {
            expect(transient.command.dx_counts * transient_final_error +
                       transient.command.dy_counts *
                           transient_final_error_y > 0.0f,
                   "延迟基础维持的二维合成命令在保持带外必须朝向最终点");
        }
        maximum_transient_base_error = std::max(
            maximum_transient_base_error, transient_base_error);
        transient_trace += " [" + std::to_string(offset) + ":" +
            std::to_string(transient_base_error) + "," +
            std::to_string(transient_final_error) + "]";
        if (transient_base_error > hold_band) {
            observed_base_overshoot = true;
        }
        if (observed_base_overshoot && transient_base_error <
                minimum_returned_base_error) {
            minimum_returned_base_error = transient_base_error;
            returned_final_error = transient_final_error;
        }
        if (observed_base_overshoot && transient_base_error < -0.1f) {
            observed_returned_base = true;
            expect(std::fabs(
                       transient_final_error - transient_base_error) <
                       0.001f && is_base_only(transient),
                   "tracking X 基础点回到原侧时，公有瞄点必须仍等于"
                   "框内基础视觉特征");
            if (transient.has_command) {
                expect(transient.command.dx_counts * transient_final_error >= 0.0f,
                       "基础点过冲后回到原侧时，整数命令不得背离补偿最终点");
            }
            break;
        }
    }
    expect(observed_base_overshoot &&
               observed_returned_base,
           "回归必须覆盖基础点短暂越过保持带后回到原侧，基础最大=" +
               std::to_string(maximum_transient_base_error) +
               "，返回基础最小=" +
               std::to_string(minimum_returned_base_error) +
               "，对应投影=" + std::to_string(returned_final_error) +
               "，轨迹=" + transient_trace);
}

void test_control_step_cannot_cross_in_box_aim_point() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.smoothing = 1.0f;
    config.counts_per_pixel_x = 1.0f;
    config.counts_per_pixel_y = 1.0f;
    config.max_counts_per_frame = 100.0f;
    Aim aim(config);

    AimFrame frame = make_frame(
        1, std::chrono::steady_clock::now() + std::chrono::seconds(1));
    frame.detections = {body_box(160.0f, 160.0f, 100.0f, 100.0f)};
    const AimResult result = aim.process(frame);
    const float reached_x = frame.control_center_x +
        result.command.dx_counts / config.counts_per_pixel_x;
    const float reached_y = frame.control_center_y +
        result.command.dy_counts / config.counts_per_pixel_y;
    expect(result.has_target &&
               result.target.aim_x >= result.target.x1 &&
               result.target.aim_x <= result.target.x2 &&
               result.target.aim_y >= result.target.y1 &&
               result.target.aim_y <= result.target.y2 &&
               reached_x >= result.target.x1 && reached_x <= result.target.x2 &&
               reached_y >= result.target.y1 && reached_y <= result.target.y2,
           "准星已在模型框内时，单帧控制不得把它推出选中框");
}

void test_public_base_and_prediction_geometry_are_separate() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.smoothing = 1.0f;
    config.counts_per_pixel_x = 1.0f;
    config.counts_per_pixel_y = 1.0f;
    config.max_counts_per_frame = 100.0f;
    config.max_center_distance = 1.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 40.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 50.0f;
    AimConfig prediction_config = config;
    prediction_config.enable_prediction = true;
    FixedCameraPredictionAim aim(config);
    FixedCameraPredictionAim prediction(prediction_config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);

    int geometry_frames = 0;
    int source_frames = 0;
    float first_base_x = 0.0f;
    AimResult result;
    AimResult prediction_result;
    for (int index = 0; index < 12; ++index) {
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::milliseconds(index * 10));
        frame.control_at = frame.captured_at + std::chrono::milliseconds(5);
        frame.lock_active = false;
        frame.detections = {body_box(
            140.0f + index * 2.0f, 120.0f + index,
            40.0f, 80.0f)};
        result = aim.process(frame);
        prediction_result = prediction.process(frame);
        expect_public_base_forecast(prediction_result, config.max_counts_per_frame);
        ++geometry_frames;
        source_frames += prediction_result.control.background_motion_use_x == AimBackgroundMotionUse::CONSUMED;
        if (index == 0) {
            first_base_x = prediction_result.target.base_aim_x;
        }
    }

    expect(result.status == AimStatus::SUCCESS && result.has_target &&
               !result.target.delay_compensation_active &&
               std::fabs(result.target.delay_compensation_ms_x) < 0.01f &&
               std::fabs(result.target.delay_compensation_ms_y) < 0.01f &&
               std::fabs(result.target.delay_compensation_ms) < 0.01f &&
               std::fabs(result.target.delay_compensation_x) < 0.001f &&
               std::fabs(result.target.delay_compensation_y) < 0.001f &&
               std::fabs(result.target.aim_x - result.target.base_aim_x) <
                   0.001f &&
               std::fabs(result.target.aim_y - result.target.base_aim_y) <
                   0.001f,
           "tracking 必须报告零投影时域并直接公开框内基础视觉特征");
    std::cout << "HISTORICAL projection16=" << (prediction_result.target.delay_compensation_active &&
       std::fabs(prediction_result.target.delay_compensation_ms_x - 16.0f) < 0.01f &&
       std::fabs(prediction_result.target.delay_compensation_ms_y - 16.0f) < 0.01f) << '\n';
    expect(geometry_frames == 12 &&
               prediction_result.target.base_aim_x > first_base_x + 1.0f &&
               std::fabs(prediction_result.target.lead_y) <= 0.001f &&
               prediction_result.target.lead_x >= 0.0f &&
               std::hypot(prediction_result.target.lead_x,
                          prediction_result.target.lead_y) <=
                   std::hypot(40.0f, 80.0f) *
                       prediction_config.max_prediction_lead_percent / 100.0f + 0.01f,
           "原12帧移动轨迹必须真实推进基础几何且只产生有界同向X前探，不制造无来源Y预测");
    std::cout << "COVERAGE geometry=" << geometry_frames << " bg=" << source_frames << '\n';
}

void test_prediction_extends_current_base_without_inventory_projection() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.smoothing = 1.0f;
    config.counts_per_pixel_x = 1.0f;
    config.counts_per_pixel_y = 1.0f;
    config.max_counts_per_frame = 100.0f;
    config.max_center_distance = 1.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 10.0f;
    config.max_delay_compensation_ms = 20.0f;
    config.max_delay_compensation_percent = 50.0f;
    config.enable_prediction = true;
    FixedCameraPredictionAim aim(config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);

    AimResult result;
    int first_horizontal_prediction_frame = -1;
    // 未取得“相对运动与命令同向”的外部运动证据时，水平 prediction 从零
    // 建立仍需连续同向确认，但真实移动不应继续等待旧 250 ms 窗口。
    for (int index = 0; index < 40; ++index) {
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::milliseconds(index * 10));
        frame.control_at = frame.captured_at +
            std::chrono::milliseconds(5);
        frame.lock_active = true;
        frame.detections = {body(180.0f + index * 2.0f, 172.0f)};
        result = aim.process(frame);
        expect_public_base_forecast(result, config.max_counts_per_frame);
        if (first_horizontal_prediction_frame < 0 && result.has_target &&
            result.target.lead_active && result.target.lead_x > 0.25f) {
            first_horizontal_prediction_frame = index;
        }
    }
    const float lead_distance = std::hypot(
        result.target.lead_x, result.target.lead_y);
    std::cout << "HISTORICAL stacked_delay_active=" << result.target.delay_compensation_active << '\n';
    expect(result.has_target && !result.target.delay_compensation_active &&
               result.target.lead_active && result.target.lead_x > 0.0f &&
               std::fabs(result.target.aim_x -
                          result.target.base_aim_x -
                          result.target.lead_x) < 0.01f &&
               lead_distance >= 0.25f && lead_distance <= 5.0f,
            "prediction必须从当前基础点按合格世界运动生成有界前探，目标=" +
                std::to_string(result.has_target) + "，延迟=" +
                std::to_string(result.target.delay_compensation_active) +
                "，prediction=" +
                std::to_string(result.target.lead_active) + "，lead_x=" +
                std::to_string(result.target.lead_x) + "，距离=" +
                std::to_string(lead_distance) + "，基础=" +
                std::to_string(result.target.base_aim_x) + "，延迟点=" +
                std::to_string(result.target.delay_compensated_aim_x) +
                "，最终点=" + std::to_string(result.target.aim_x));
    expect(first_horizontal_prediction_frame >= 0 &&
               first_horizontal_prediction_frame <= 20,
           "持续水平移动必须在 200 ms 内建立可见 prediction，首帧=" +
               std::to_string(first_horizontal_prediction_frame));
}

void test_horizontal_prediction_startup_rejects_static_camera_feedback() {
    constexpr int kActuationDelayFrames = 10;
    constexpr int kFrameCount = 480;
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.40f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 12.0f;
    config.acquisition_range_percent = 100.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 40.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = true;
    config.max_prediction_horizon_ms = 16.0f;
    Aim aim(config);

    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    std::array<int, kActuationDelayFrames> delayed_commands{};
    constexpr float kStaticWorldTargetX = 36.0f;
    float camera_x = 0.0f;    FixtureBackground fixture_background;
    int horizontal_prediction_frames = 0;
    float maximum_horizontal_lead = 0.0f;

    for (int index = 0; index < kFrameCount; ++index) {
        const int delay_slot = index % kActuationDelayFrames;
        camera_x += delayed_commands[delay_slot] /
            config.counts_per_pixel_x * 0.15f;
        delayed_commands[delay_slot] = 0;

        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(
                static_cast<long long>(index * 1000000.0f / 240.0f)));
        frame.control_at = frame.captured_at + std::chrono::milliseconds(1);
        frame.lock_active = true;
        frame.detections = {body_box(
            160.0f + kStaticWorldTargetX - camera_x,
            172.0f, 40.0f, 80.0f)};
        fixture_background.observe(frame, camera_x);        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "静止水平相机反馈回归必须逐帧保留合法目标");
        if (!result.has_target) continue;

        const float horizontal_lead = std::fabs(result.target.lead_x);
        maximum_horizontal_lead = std::max(
            maximum_horizontal_lead, horizontal_lead);
        if (result.target.lead_active && horizontal_lead > 0.25f) {
            ++horizontal_prediction_frames;
        }
        if (result.has_command) {
            delayed_commands[delay_slot] = result.command.dx_counts;
        }
    }

    expect(horizontal_prediction_frames == 0 &&
               maximum_horizontal_lead <= 0.25f,
           "缩短首次 X 确认后，静止目标的 10 帧相机归位反馈仍不得误建 prediction，帧=" +
               std::to_string(horizontal_prediction_frames) + "，最大 lead=" +
               std::to_string(maximum_horizontal_lead));
}

void test_prediction_never_changes_base_tracking_sequence() {
    AimConfig tracking_config;
    tracking_config.min_confirmed_hits = 1;
    tracking_config.deadzone_pixels = 0.75f;
    tracking_config.smoothing = 0.475f;
    tracking_config.counts_per_pixel_x = 0.40f;
    tracking_config.counts_per_pixel_y = 0.40f;
    tracking_config.max_counts_per_frame = 12.0f;
    tracking_config.acquisition_range_percent = 100.0f;
    tracking_config.enable_delay_compensation = true;
    tracking_config.control_delay_ms = 15.0f;
    tracking_config.max_delay_compensation_ms = 16.0f;
    tracking_config.max_delay_compensation_percent = 15.0f;
    AimConfig prediction_config = tracking_config;
    prediction_config.enable_prediction = true;
    FixedCameraPredictionAim tracking(tracking_config);
    FixedCameraPredictionAim prediction(prediction_config);
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    int lead_active_frames = 0;
    int different_final_frames = 0;

    // 两个实例消费完全相同的平移+框宽高形变序列，但各自保留
    // 不同的控制器、命令历史和 prediction 状态。这是基础控制点的强不变量：
    // 即使预测已真正活动，每帧轨迹框、速度与基础点也必须与 tracking 逐位相同。
    for (int index = 0; index < 240; ++index) {
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(
                static_cast<long long>(index * 1000000.0f / 60.0f)));
        frame.control_at = frame.captured_at + std::chrono::milliseconds(2);
        frame.lock_active = true;
        const float center_x = 220.0f - index * 2.5f;
        const float width = 40.0f + static_cast<float>((index % 6) - 3) * 1.4f;
        const float height = 80.0f + static_cast<float>((index % 5) - 2) * 1.6f;
        frame.detections = {body_box(center_x, 160.0f, width, height)};
        const AimResult tracking_result = tracking.process(frame);
        const AimResult prediction_result = prediction.process(frame);
        expect(tracking_result.status == AimStatus::SUCCESS &&
                   prediction_result.status == AimStatus::SUCCESS &&
                   tracking_result.has_target && prediction_result.has_target,
               "prediction 基础点不变量回归每帧必须保留合法目标");
        if (!tracking_result.has_target || !prediction_result.has_target) {
            continue;
        }
        expect(tracking_result.target.track_id ==
                   prediction_result.target.track_id &&
                   tracking_result.target.state ==
                   prediction_result.target.state &&
                   tracking_result.target.x1 == prediction_result.target.x1 &&
                   tracking_result.target.y1 == prediction_result.target.y1 &&
                   tracking_result.target.x2 == prediction_result.target.x2 &&
                   tracking_result.target.y2 == prediction_result.target.y2 &&
                   tracking_result.target.velocity_x ==
                   prediction_result.target.velocity_x &&
                   tracking_result.target.velocity_y ==
                   prediction_result.target.velocity_y &&
                   tracking_result.target.base_aim_x ==
                   prediction_result.target.base_aim_x &&
                   tracking_result.target.base_aim_y ==
                   prediction_result.target.base_aim_y &&
                   prediction_result.target.prediction_aim_x ==
                       prediction_result.target.aim_x &&
                   prediction_result.target.prediction_aim_y ==
                       prediction_result.target.aim_y,
               "prediction 开关不得改变任何 tracking 轨迹或基础控制点字段");
        if (prediction_result.target.lead_active) {
            ++lead_active_frames;
        }
        if (std::fabs(prediction_result.target.aim_x -
                      tracking_result.target.aim_x) > 0.25f ||
            std::fabs(prediction_result.target.aim_y -
                      tracking_result.target.aim_y) > 0.25f) {
            ++different_final_frames;
        }
    }

    expect(lead_active_frames >= 60 && different_final_frames >= 60,
           "基础点相同的同时 prediction 最终点必须真正产生独立前探，活动=" +
               std::to_string(lead_active_frames) + "，差异=" +
               std::to_string(different_final_frames));
}

void test_short_glide_preserves_base_tracking_hold() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.max_lost_frames = 3;
    config.deadzone_pixels = 0.75f;
    config.smoothing = 0.50f;
    config.counts_per_pixel_x = 0.40f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 12.0f;
    config.acquisition_range_percent = 100.0f;
    Aim aim(config);

    constexpr float kFrameSeconds = 1.0f / 240.0f;
    constexpr float kTargetVelocity = 180.0f;
    constexpr float kCameraResponse = 0.85f;
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    float world_target_x = 32.0f;
    float camera_x = 0.0f;
    int first_recovery_command = -1;
    std::uint64_t held_track_id = 0;

    for (int index = 0; index < 220; ++index) {
        world_target_x += kTargetVelocity * kFrameSeconds;
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(
                static_cast<long long>(index * 1000000.0f / 240.0f)));
        // 两帧滑行期间模拟用户已经释放物理安全门。恢复同一 Track 时既要
        // 接回基础前馈，也不能继承释放前的 X 输出方向/反向证据。
        frame.lock_active = index < 150 || index > 151;
        if (index < 150 || index > 151) {
            frame.detections = {
                body(160.0f + world_target_x - camera_x, 160.0f)};
        }
        const AimResult result = aim.process(frame);
        if (index == 149) held_track_id = result.target.track_id;
        if (index >= 152) {
            expect(result.has_target && result.target.track_id == held_track_id,
                   "松键滑行后仍须保持同一轨迹，不能以重新建轨逃过恢复合同");
            if (index == 152) expect(!result.has_command,
                   "松键后重新接管以零额度开始，运动维持不得绕过过渡");
        }
        if (index == 150 || index == 151) {
            expect(result.has_target && result.target.predicted &&
                       !result.has_command,
                   "短时滑行必须保留轨迹但禁止发送物理命令");
        }
        if (result.has_command) {
            camera_x += result.command.dx_counts /
                config.counts_per_pixel_x * kCameraResponse;
            if (index >= 152 && first_recovery_command < 0) {
                first_recovery_command = index;
            }
        }
    }

    expect(first_recovery_command > 152 && first_recovery_command <= 156,
           "同轨迹重新按键应在首20ms有效过渡内开始恢复输出，首次恢复命令帧=" +
               std::to_string(first_recovery_command));
    expect(std::fabs(world_target_x - camera_x) <= 3.0f,
           "短时滑行恢复后不得因重建基础保持量留下持续滞后，误差=" +
               std::to_string(std::fabs(world_target_x - camera_x)));
}

void test_prediction_layer_keeps_base_tracking_hold_continuous() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.75f;
    config.smoothing = 0.50f;
    config.counts_per_pixel_x = 0.40f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 12.0f;
    config.acquisition_range_percent = 100.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 16.0f;
    config.enable_prediction = true;
    Aim aim(config);

    constexpr float kFrameSeconds = 1.0f / 240.0f;
    constexpr float kTargetVelocity = 180.0f;
    // 低响应闭环让目标在屏幕坐标中持续远离准星，从而稳定触发 prediction；
    // 本测试验证状态连续性，不用于模拟已标定的真实镜头响应。
    constexpr float kCameraResponse = 0.01f;
    const auto base = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    // 初始轴向误差显式超过按目标框对角线归一化的 prediction 进入阈值，
    // 保证本回归确实覆盖提前量状态，而不是只运行基础 tracking。
    float world_target_x = 20.0f;
    float camera_x = 0.0f;    FixtureBackground fixture_background;
    int lead_active_frames = 0;
    int consecutive_no_command = 0;
    int maximum_no_command = 0;
    float maximum_velocity = 0.0f;
    float maximum_error = 0.0f;

    for (int index = 0; index < 140; ++index) {
        world_target_x += kTargetVelocity * kFrameSeconds;
        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1),
            base + std::chrono::microseconds(
                static_cast<long long>(index * 1000000.0f / 240.0f)));
        frame.control_at = frame.captured_at + std::chrono::milliseconds(1);
        frame.lock_active = true;
        frame.detections = {
            body(160.0f + world_target_x - camera_x, 160.0f)};
        fixture_background.observe(frame, camera_x);        const AimResult result = aim.process(frame);
        if (result.has_target && result.target.lead_active) {
            ++lead_active_frames;
        }
        if (result.has_target) {
            maximum_velocity = std::max(
                maximum_velocity, result.target.velocity_x);
            maximum_error = std::max(
                maximum_error,
                result.target.delay_compensated_aim_x -
                    frame.control_center_x);
        }
        if (result.has_command) {
            camera_x += result.command.dx_counts /
                config.counts_per_pixel_x * kCameraResponse;
            consecutive_no_command = 0;
        } else if (index >= 40) {
            ++consecutive_no_command;
            maximum_no_command = std::max(
                maximum_no_command, consecutive_no_command);
        }
    }

    expect(lead_active_frames > 0,
           "prediction 连续性回归必须实际覆盖提前量活动帧，最大速度=" +
               std::to_string(maximum_velocity) + "，最大误差=" +
               std::to_string(maximum_error));
    expect(maximum_no_command <= 1,
           "prediction 活动不得重置基础 tracking 保持量，最长停发=" +
               std::to_string(maximum_no_command));
}

void test_prediction_adds_continuous_delay_derived_lead() {
    struct Metrics {
        float control_error_sum = 0.0f;
        int control_error_samples = 0;
        int lead_active_frames = 0;
        int late_stationary_lead_frames = 0;
        int late_stationary_command_frames = 0;
        float maximum_stationary_lead = 0.0f;
        float maximum_stationary_error = 0.0f;
        float stop_tolerance = 0.0f;
        float maximum_stationary_base_error = 0.0f;
        float maximum_stationary_offset = 0.0f;
        int stationary_samples = 0;
        int stationary_direction_reversals = 0;
        int direct_command_reversals = 0;
        int invalid_sampled_crossings = 0;
        int zero_mediated_command_reversals = 0;
        int maximum_command_step = 0;
        int maximum_lead_command_step = 0;
        int maximum_command_step_frame = -1;
        int maximum_command_step_before = 0;
        int maximum_command_step_after = 0;
        std::string command_reversal_trace;
    };
    const auto run = [](bool prediction_enabled) {
        AimConfig config;
        config.min_confirmed_hits = 1;
        config.deadzone_pixels = 0.75f;
        config.smoothing = 0.475f;
        config.counts_per_pixel_x = 0.40f;
        config.counts_per_pixel_y = 0.40f;
        config.max_counts_per_frame = 12.0f;
        config.acquisition_range_percent = 100.0f;
        config.enable_delay_compensation = true;
        config.control_delay_ms = 15.0f;
        config.max_delay_compensation_ms = 16.0f;
        config.enable_prediction = prediction_enabled;
        Aim aim(config);

        constexpr int kFrameCount = 440;
        constexpr int kMovingFrameCount = 300;
        constexpr int kCommandDelayFrames = 4;
        constexpr float kFrameSeconds = 1.0f / 240.0f;
        constexpr float kTargetVelocity = 180.0f;
        // 与已验证的延迟闭环使用同一保守相机响应，避免把未标定的超高
        // 响应合成模型误当作产品稳定性要求。
        constexpr float kCameraResponse = 0.20f;
        float world_target_x = 24.0f;
        float camera_x = 0.0f;
        FixtureBackground fixture_background;
        float delayed_commands[kCommandDelayFrames]{};
        int previous_stationary_command_sign = 0;
        int previous_nonzero_command_sign = 0;
        int previous_horizontal_command = 0;
        float previous_floating_request = 0.0f;
        bool have_previous_command = false;
        Metrics metrics;
        metrics.stop_tolerance = 2.0f * config.deadzone_pixels;
        float previous_offset_x = 0.0f;
        float previous_offset_y = 0.0f;
        auto previous_at = std::chrono::steady_clock::time_point{};
        const auto base = std::chrono::steady_clock::now() +
            std::chrono::seconds(1);

        for (int index = 0; index < kFrameCount; ++index) {
            const int slot = index % kCommandDelayFrames;
            camera_x += delayed_commands[slot] /
                config.counts_per_pixel_x * kCameraResponse;
            delayed_commands[slot] = 0.0f;
            if (index < kMovingFrameCount) {
                world_target_x += kTargetVelocity * kFrameSeconds;
            }

            AimFrame frame = make_frame(
                static_cast<std::uint64_t>(index + 1),
                base + std::chrono::microseconds(
                    static_cast<long long>(
                        index * 1000000.0f / 240.0f)));
            frame.control_at = frame.captured_at +
                std::chrono::milliseconds(2);
            frame.lock_active = true;
            frame.detections = {
                body(160.0f + world_target_x - camera_x, 160.0f)};
            fixture_background.observe(frame, camera_x);
            const AimResult result = aim.process(frame);
            expect(result.status == AimStatus::SUCCESS && result.has_target,
                   "延迟 prediction 闭环回归必须每帧保留合法目标");
            if (!result.has_target) continue;
            if (index >= 20 && index < kMovingFrameCount &&
                result.target.lead_active) {
                ++metrics.lead_active_frames;
            }
            if (index >= 100 && index < kMovingFrameCount - 20) {
                // tracking 以延迟点为控制目标；prediction 则必须允许延迟点
                // 落在准星后方，只要求真正发送控制的最终预测点保持收敛。
                const float control_point_x = prediction_enabled
                    ? result.target.aim_x
                    : result.target.delay_compensated_aim_x;
                metrics.control_error_sum += std::fabs(
                    control_point_x - frame.control_center_x);
                ++metrics.control_error_samples;
            }
            expect(std::hypot(static_cast<float>(result.command.dx_counts),
                              static_cast<float>(result.command.dy_counts)) <=
                       config.max_counts_per_frame + 0.001f,
                   "连续预测回归必须保持原二维命令上限");
            const float offset_x = result.target.aim_x - result.target.base_aim_x;
            const float offset_y = result.target.aim_y - result.target.base_aim_y;
            expect(std::isfinite(offset_x) && std::isfinite(offset_y) &&
                       std::isfinite(result.target.base_aim_x) &&
                       std::isfinite(result.target.aim_x),
                   "停止回归公开点和偏移必须有限");
            if (index >= kMovingFrameCount && previous_at !=
                    std::chrono::steady_clock::time_point{}) {
                const float dt = std::chrono::duration<float>(
                    frame.captured_at - previous_at).count();
                const float diagonal = std::hypot(result.target.x2 - result.target.x1,
                                                  result.target.y2 - result.target.y1);
                expect(std::hypot(offset_x - previous_offset_x,
                                  offset_y - previous_offset_y) <=
                           diagonal * 1.5f * dt + 0.001f,
                       "预测停止回位不得绕过原偏移slew");
            }
            previous_offset_x = offset_x;
            previous_offset_y = offset_y;
            previous_at = frame.captured_at;
            if (index >= 400) {
                ++metrics.stationary_samples;
                metrics.maximum_stationary_base_error = std::max(
                    metrics.maximum_stationary_base_error,
                    std::fabs(result.target.base_aim_x - frame.control_center_x));
                metrics.maximum_stationary_offset = std::max(
                    metrics.maximum_stationary_offset, std::fabs(offset_x));
                if (result.target.lead_active) {
                    ++metrics.late_stationary_lead_frames;
                }
                metrics.maximum_stationary_lead = std::max(
                    metrics.maximum_stationary_lead,
                    std::fabs(result.target.lead_x));
                metrics.maximum_stationary_error = std::max(
                    metrics.maximum_stationary_error,
                    std::fabs(result.target.aim_x -
                              frame.control_center_x));
            }
            const int horizontal_command = result.has_command
                ? result.command.dx_counts : 0;
            if (result.has_command) {
                const int command_sign = horizontal_command < 0 ? -1 :
                    (horizontal_command > 0 ? 1 : 0);
                if (index < kMovingFrameCount && command_sign != 0 &&
                    previous_nonzero_command_sign != 0 &&
                    command_sign != previous_nonzero_command_sign) {
                    ++metrics.zero_mediated_command_reversals;
                    if (metrics.command_reversal_trace.empty()) {
                        metrics.command_reversal_trace =
                            "帧=" + std::to_string(index) +
                            "，前向=" +
                            std::to_string(previous_nonzero_command_sign) +
                            "，当前命令=" +
                            std::to_string(horizontal_command) +
                            "，base=" +
                            std::to_string(result.target.base_aim_x) +
                            "，delay=" +
                            std::to_string(
                                result.target.delay_compensated_aim_x) +
                            "，final=" +
                            std::to_string(result.target.aim_x) +
                            "，lead=" +
                            std::to_string(result.target.lead_x);
                    }
                }
                if (command_sign != 0) previous_nonzero_command_sign = command_sign;
                if (have_previous_command) {
                    const int command_step = std::abs(
                        horizontal_command - previous_horizontal_command);
                    if (result.target.lead_active) {
                        metrics.maximum_lead_command_step = std::max(
                            metrics.maximum_lead_command_step, command_step);
                    }
                    if (command_step > metrics.maximum_command_step) {
                        metrics.maximum_command_step = command_step;
                        metrics.maximum_command_step_frame = index;
                        metrics.maximum_command_step_before =
                            previous_horizontal_command;
                        metrics.maximum_command_step_after =
                            horizontal_command;
                    }
                    if (horizontal_command * previous_horizontal_command < 0) {
                        ++metrics.direct_command_reversals;
                        if (!(previous_floating_request * result.control.shaped_x_counts <= 0.0f &&
                              std::isfinite(result.control.shaped_x_counts) && command_step <= 4))
                            ++metrics.invalid_sampled_crossings;
                    }
                }
                previous_horizontal_command = horizontal_command;
                have_previous_command = true;
            } else {
                previous_horizontal_command = 0;
                have_previous_command = false;
            }
            previous_floating_request = result.control.shaped_x_counts;
            if (result.has_command) {
                delayed_commands[slot] =
                    static_cast<float>(result.command.dx_counts);
                if (index >= 400 && result.command.dx_counts != 0) {
                    ++metrics.late_stationary_command_frames;
                    const int sign = result.command.dx_counts < 0 ? -1 : 1;
                    if (previous_stationary_command_sign != 0 &&
                        sign != previous_stationary_command_sign) {
                        ++metrics.stationary_direction_reversals;
                    }
                    previous_stationary_command_sign = sign;
                }
            }
        }
        return metrics;
    };

    const Metrics tracking = run(false);
    const Metrics prediction = run(true);
    const float tracking_mean = tracking.control_error_sum /
        static_cast<float>(tracking.control_error_samples);
    const float prediction_mean = prediction.control_error_sum /
        static_cast<float>(prediction.control_error_samples);
    expect(prediction.lead_active_frames >= 220,
           "匀速闭环开启 prediction 后必须持续从延迟补偿点产生提前量，实际=" +
               std::to_string(prediction.lead_active_frames));
    expect(prediction_mean <= 3.3f,
           "prediction 最终点平均误差不得超过 3.3 px，tracking=" +
               std::to_string(tracking_mean) + "，prediction=" +
               std::to_string(prediction_mean));
    expect(prediction.invalid_sampled_crossings == 0 &&
               prediction.zero_mediated_command_reversals == 0 &&
               prediction.maximum_lead_command_step <= 4 &&
               prediction.maximum_command_step <= std::max(4, tracking.maximum_command_step),
           "可见预测提前须保持过零和原step边界，启动不得增加独立tracking阶跃，直接反转=" +
               std::to_string(prediction.direct_command_reversals) +
               "，经零反转=" +
               std::to_string(prediction.zero_mediated_command_reversals) +
               "，tracking 经零反转=" +
               std::to_string(tracking.zero_mediated_command_reversals) +
               "，活动预测最大阶跃=" + std::to_string(prediction.maximum_lead_command_step) +
               "，最大阶跃=" +
               std::to_string(prediction.maximum_command_step) +
               "，帧=" +
               std::to_string(prediction.maximum_command_step_frame) +
               "，命令=" +
               std::to_string(prediction.maximum_command_step_before) +
               "→" +
               std::to_string(prediction.maximum_command_step_after) +
               "，首个经零反转=" + prediction.command_reversal_trace);
    expect(prediction.maximum_stationary_lead <= 0.50f &&
               prediction.stationary_samples == 40 &&
               prediction.maximum_stationary_base_error <= prediction.stop_tolerance &&
               prediction.maximum_stationary_error <= prediction.stop_tolerance &&
               prediction.maximum_stationary_offset <= prediction.stop_tolerance &&
               prediction.stationary_direction_reversals <= 2,
           "原停止末窗必须收敛当前base/public并收回总预测偏移，不得停在历史提前位置；"
           "base/public/offset=" +
               std::to_string(prediction.maximum_stationary_base_error) + "/" +
               std::to_string(prediction.maximum_stationary_error) + "/" +
               std::to_string(prediction.maximum_stationary_offset) +
               "，容差=" + std::to_string(prediction.stop_tolerance) +
               "，方向反转=" + std::to_string(prediction.stationary_direction_reversals));
}

} // namespace

void test_identified_x_plant_random_move_closes_physical_lag() {
    using aim_x_plant_replay_fixture::kPlantDelayFrames;
    using aim_x_plant_replay_fixture::kPlantPixelsPerCount;
    using aim_x_plant_replay_fixture::kSamples;
    using aim_x_plant_replay_fixture::kWarmupSamplesPerSegment;

    AimConfig config;
    config.high_confidence = 0.25f;
    config.low_confidence = 0.10f;
    config.min_confirmed_hits = 2;
    config.acquisition_range_percent = 90.0f;
    config.body_aim_height_ratio = 0.35f;
    config.body_aim_range_percent = 50.0f;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.400f;
    config.max_counts_per_frame = 14.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = false;

    const std::array<std::pair<std::size_t, std::size_t>, 3> segments{{
        {0, 300}, {300, 570}, {570, 840}}};
    std::vector<float> absolute_errors;
    int crosshair_outside_x_frames = 0;
    int command_direction_violations = 0;
    int command_limit_violations = 0;
    int vertical_command_frames = 0;
    int modelled_response_frames = 0;
    int source_phase_frames = 0;

    for (const auto& [begin, end] : segments) {
        Aim aim(config);
        std::array<int, kPlantDelayFrames> delayed_commands{};
        auto captured_at = std::chrono::steady_clock::now() +
            std::chrono::seconds(1);
        float world_center_x = 160.0f;
        float camera_background_x = 0.0f;

        for (std::size_t index = begin; index < end; ++index) {
            const auto& sample = kSamples[index];
            const std::size_t local_index = index - begin;
            expect(sample.reset == (local_index == 0),
                   "已辨识 X plant fixture 必须显式标记三个独立窗口边界");
            const std::size_t delay_slot =
                local_index % delayed_commands.size();
            camera_background_x -=
                static_cast<float>(delayed_commands[delay_slot]) *
                kPlantPixelsPerCount;
            delayed_commands[delay_slot] = 0;
            if (local_index != 0) {
                captured_at += std::chrono::microseconds(
                    sample.dt_microseconds);
            }
            world_center_x +=
                static_cast<float>(sample.world_delta_millipixels) /
                1000.0f;
            const float width =
                static_cast<float>(sample.width_centipixels) / 100.0f;
            const float height =
                static_cast<float>(sample.height_centipixels) / 100.0f;
            const float observed_center_x =
                world_center_x + camera_background_x;

            AimFrame frame = make_frame(
                static_cast<std::uint64_t>(local_index + 1), captured_at);
            frame.control_at = captured_at + std::chrono::milliseconds(3);
            frame.lock_active = true;
            frame.detections = {body_box(
                observed_center_x,
                frame.control_center_y + height * 0.15f,
                width, height)};
            const AimResult result = aim.process(frame);
            expect(result.status == AimStatus::SUCCESS &&
                       (local_index == 0 || result.has_target),
                   "已辨识 X plant 闭环除每段首个 tentative 样本外必须保留目标");
            if (!result.has_target) continue;
            expect_current_horizontal_base(result, "已辨识 X plant 闭环");

            if (result.has_command) {
                delayed_commands[delay_slot] = result.command.dx_counts;
                expect(aim.record_backend_completed_command(
                           frame.sequence,
                           frame.control_at + std::chrono::microseconds(100),
                           result.command.dx_counts,
                           result.command.dy_counts),
                       "已辨识 X plant 闭环必须写回同序列完成命令");
            }
            if (result.control.modelled_response_x_counts != 0.0f) {
                ++modelled_response_frames;
            }
            if (result.control.observer_phase_command_x_counts != 0.0f) {
                ++source_phase_frames;
            }
            if (local_index < static_cast<std::size_t>(
                                  kWarmupSamplesPerSegment)) {
                continue;
            }

            const float error_x =
                result.target.base_aim_x - frame.control_center_x;
            absolute_errors.push_back(std::fabs(error_x));
            if (frame.control_center_x < result.target.matched_observation_x1 ||
                frame.control_center_x > result.target.matched_observation_x2) {
                ++crosshair_outside_x_frames;
            }
            if (result.command.dx_counts != 0 &&
                result.command.dx_counts * error_x <= 0.0f) {
                ++command_direction_violations;
            }
            if (std::hypot(
                    static_cast<float>(result.command.dx_counts),
                    static_cast<float>(result.command.dy_counts)) >
                config.max_counts_per_frame + 0.001f) {
                ++command_limit_violations;
            }
            if (result.command.dy_counts != 0) {
                ++vertical_command_frames;
            }
        }
    }

    const auto percentile = [](std::vector<float> values, float ratio) {
        std::sort(values.begin(), values.end());
        const std::size_t index = static_cast<std::size_t>(std::clamp(
            ratio * static_cast<float>(values.size() - 1),
            0.0f, static_cast<float>(values.size() - 1)));
        return values[index];
    };
    const float error_p50 = percentile(absolute_errors, 0.50f);
    const float error_p95 = percentile(absolute_errors, 0.95f);
    const float maximum_error =
        *std::max_element(absolute_errors.begin(), absolute_errors.end());
    std::cout << "已辨识 X plant 闭环: 误差 P50/P95/max="
              << error_p50 << "/" << error_p95 << "/" << maximum_error
              << "，X 出框=" << crosshair_outside_x_frames
              << "，model/phase=" << modelled_response_frames << "/"
              << source_phase_frames << '\n';
    expect(error_p50 <= 5.20f && error_p95 <= 10.10f &&
               crosshair_outside_x_frames <= 44 &&
               modelled_response_frames > 0,
           "已辨识 X plant 闭环必须把 P50/P95 至少收缩约 15%、出框至少减半并实际消费 plant；"
           "误差 P50/P95/max=" +
               std::to_string(error_p50) + "/" +
               std::to_string(error_p95) + "/" +
               std::to_string(maximum_error) +
               "，X 出框=" + std::to_string(crosshair_outside_x_frames) +
               "，model/phase=" + std::to_string(modelled_response_frames) +
               "/" + std::to_string(source_phase_frames));
    expect(command_direction_violations == 0 &&
               command_limit_violations == 0 && vertical_command_frames == 0,
           "已辨识 X plant 优化不得改变方向、二维上限或冻结 Y，违规=" +
               std::to_string(command_direction_violations) + "/" +
               std::to_string(command_limit_violations) + "/" +
               std::to_string(vertical_command_frames));
}

void test_identified_x_plant_holdout_does_not_cap_motion_at_position_error() {
    using aim_x_plant_holdout_fixture::kPlantDelayFrames;
    using aim_x_plant_holdout_fixture::kPlantPixelsPerCount;
    using aim_x_plant_holdout_fixture::kSamples;
    using aim_x_plant_holdout_fixture::kSegmentCount;
    using aim_x_plant_holdout_fixture::kSegmentSamples;
    using aim_x_plant_holdout_fixture::kWarmupSamplesPerSegment;

    AimConfig config;
    config.high_confidence = 0.25f;
    config.low_confidence = 0.10f;
    config.min_confirmed_hits = 2;
    config.acquisition_range_percent = 90.0f;
    config.body_aim_height_ratio = 0.35f;
    config.body_aim_range_percent = 50.0f;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.400f;
    config.max_counts_per_frame = 14.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = false;

    std::vector<float> absolute_errors;
    int crosshair_outside_x_frames = 0;
    int command_direction_violations = 0;
    int command_limit_violations = 0;
    int vertical_command_frames = 0;
    int modelled_response_frames = 0;
    int response_above_proportional_frames = 0;

    for (int segment = 0; segment < kSegmentCount; ++segment) {
        Aim aim(config);
        std::array<int, kPlantDelayFrames> delayed_commands{};
        auto captured_at = std::chrono::steady_clock::now() +
            std::chrono::seconds(1);
        float world_center_x = 160.0f;
        float camera_background_x = 0.0f;
        const std::size_t begin = static_cast<std::size_t>(
            segment * kSegmentSamples);
        const std::size_t end = begin + kSegmentSamples;

        for (std::size_t index = begin; index < end; ++index) {
            const auto& sample = kSamples[index];
            const std::size_t local_index = index - begin;
            expect(sample.reset == (local_index == 0),
                   "b4efc021 plant 留出 fixture 必须显式标记四个固定时间窗口");
            const std::size_t delay_slot =
                local_index % delayed_commands.size();
            camera_background_x -=
                static_cast<float>(delayed_commands[delay_slot]) *
                kPlantPixelsPerCount;
            delayed_commands[delay_slot] = 0;
            if (local_index != 0) {
                captured_at += std::chrono::microseconds(
                    sample.dt_microseconds);
            }
            world_center_x +=
                static_cast<float>(sample.world_delta_millipixels) /
                1000.0f;
            const float width =
                static_cast<float>(sample.width_centipixels) / 100.0f;
            const float height =
                static_cast<float>(sample.height_centipixels) / 100.0f;
            const float observed_center_x =
                world_center_x + camera_background_x;

            AimFrame frame = make_frame(
                static_cast<std::uint64_t>(local_index + 1), captured_at);
            frame.control_at = captured_at + std::chrono::milliseconds(3);
            frame.lock_active = true;
            frame.detections = {body_box(
                observed_center_x,
                frame.control_center_y + height * 0.15f,
                width, height)};
            const AimResult result = aim.process(frame);
            expect(result.status == AimStatus::SUCCESS &&
                       (local_index == 0 || result.has_target),
                   "b4efc021 plant 留出闭环除每段首个 tentative 样本外必须保留目标，段/样本=" +
                       std::to_string(segment) + "/" +
                       std::to_string(local_index) +
                       "，观测中心/宽=" +
                       std::to_string(observed_center_x) + "/" +
                       std::to_string(width));
            if (!result.has_target) continue;
            expect_current_horizontal_base(result, "b4efc021 plant 留出闭环");

            if (result.has_command) {
                delayed_commands[delay_slot] = result.command.dx_counts;
                expect(aim.record_backend_completed_command(
                           frame.sequence,
                           frame.control_at + std::chrono::microseconds(100),
                           result.command.dx_counts,
                           result.command.dy_counts),
                       "b4efc021 plant 留出闭环必须写回同序列完成命令");
            }
            if (result.control.modelled_response_x_counts != 0.0f) {
                ++modelled_response_frames;
            }
            if (std::fabs(result.control.modelled_response_x_counts) >
                std::fabs(result.control.proportional_x_counts) + 0.001f) {
                ++response_above_proportional_frames;
            }
            if (local_index < static_cast<std::size_t>(
                                  kWarmupSamplesPerSegment)) {
                continue;
            }

            const float error_x =
                result.target.base_aim_x - frame.control_center_x;
            absolute_errors.push_back(std::fabs(error_x));
            if (frame.control_center_x < result.target.matched_observation_x1 ||
                frame.control_center_x > result.target.matched_observation_x2) {
                ++crosshair_outside_x_frames;
            }
            if (result.command.dx_counts != 0 &&
                result.command.dx_counts * error_x <= 0.0f) {
                ++command_direction_violations;
            }
            if (std::hypot(
                    static_cast<float>(result.command.dx_counts),
                    static_cast<float>(result.command.dy_counts)) >
                config.max_counts_per_frame + 0.001f) {
                ++command_limit_violations;
            }
            if (result.command.dy_counts != 0) {
                ++vertical_command_frames;
            }
        }
    }

    const auto percentile = [](std::vector<float> values, float ratio) {
        std::sort(values.begin(), values.end());
        const std::size_t index = static_cast<std::size_t>(std::clamp(
            ratio * static_cast<float>(values.size() - 1),
            0.0f, static_cast<float>(values.size() - 1)));
        return values[index];
    };
    const float error_p50 = percentile(absolute_errors, 0.50f);
    const float error_p95 = percentile(absolute_errors, 0.95f);
    const float maximum_error =
        *std::max_element(absolute_errors.begin(), absolute_errors.end());
    std::cout << "b4efc021 X plant 留出闭环: 误差 P50/P95/max="
              << error_p50 << "/" << error_p95 << "/" << maximum_error
              << "，X 出框=" << crosshair_outside_x_frames
              << "，model/P以上=" << modelled_response_frames << "/"
              << response_above_proportional_frames << '\n';
    expect(error_p50 <= 4.60f && error_p95 <= 7.75f &&
               crosshair_outside_x_frames <= 6 &&
               response_above_proportional_frames >= 500 &&
               modelled_response_frames > 0,
           "b4efc021 留出闭环必须降低尾部 X 滞后和出框，并证明目标维持量"
           "不再被当前位置比例项永久封顶；P 以上帧=" +
               std::to_string(response_above_proportional_frames) +
               "，误差 P50/P95/max=" + std::to_string(error_p50) + "/" +
               std::to_string(error_p95) + "/" +
               std::to_string(maximum_error) +
               "，X 出框=" + std::to_string(crosshair_outside_x_frames));
    expect(command_direction_violations == 0 &&
               command_limit_violations == 0 && vertical_command_frames == 0,
           "b4efc021 X plant 留出优化不得改变方向、二维上限或冻结 Y，违规=" +
               std::to_string(command_direction_violations) + "/" +
               std::to_string(command_limit_violations) + "/" +
               std::to_string(vertical_command_frames));
}

void test_latest_physical_opening_responsibility_reduces_x_lag() {
    using aim_x_two_dof_holdout_fixture::kPlantDelayFrames;
    using aim_x_two_dof_holdout_fixture::kPlantPixelsPerCount;
    using aim_x_two_dof_holdout_fixture::kSamples;
    using aim_x_two_dof_holdout_fixture::kSegmentCount;
    using aim_x_two_dof_holdout_fixture::kSegmentSamples;
    using aim_x_two_dof_holdout_fixture::kWarmupSamplesPerSegment;

    AimConfig config;
    config.high_confidence = 0.25f;
    config.low_confidence = 0.10f;
    config.min_confirmed_hits = 2;
    config.acquisition_range_percent = 90.0f;
    config.body_aim_height_ratio = 0.35f;
    config.body_aim_range_percent = 50.0f;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.400f;
    config.max_counts_per_frame = 14.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = false;

    std::vector<float> absolute_errors;
    int crosshair_outside_x_frames = 0;
    int opening_target_motion_frames = 0;
    int opening_integral_aligned_frames = 0;
    int opening_modelled_response_frames = 0;
    int command_direction_violations = 0;
    int command_limit_violations = 0;
    int vertical_command_frames = 0;

    for (int segment = 0; segment < kSegmentCount; ++segment) {
        Aim aim(config);
        std::array<int, kPlantDelayFrames> delayed_commands{};
        auto captured_at = std::chrono::steady_clock::now() +
            std::chrono::seconds(1);
        float world_center_x = 160.0f;
        float camera_background_x = 0.0f;
        const std::size_t begin = static_cast<std::size_t>(
            segment * kSegmentSamples);
        const std::size_t end = begin + kSegmentSamples;

        for (std::size_t index = begin; index < end; ++index) {
            const auto& sample = kSamples[index];
            const std::size_t local_index = index - begin;
            expect(sample.reset == (local_index == 0),
                   "a4da95fc 两自由度留出 fixture 必须显式标记四个固定时间窗口");
            const std::size_t delay_slot =
                local_index % delayed_commands.size();
            camera_background_x -=
                static_cast<float>(delayed_commands[delay_slot]) *
                kPlantPixelsPerCount;
            delayed_commands[delay_slot] = 0;
            if (local_index != 0) {
                captured_at += std::chrono::microseconds(
                    sample.dt_microseconds);
            }
            const float world_delta_x =
                static_cast<float>(sample.world_delta_millipixels) /
                1000.0f;
            world_center_x += world_delta_x;
            const float width =
                static_cast<float>(sample.width_centipixels) / 100.0f;
            const float height =
                static_cast<float>(sample.height_centipixels) / 100.0f;
            const float observed_center_x =
                world_center_x + camera_background_x;

            AimFrame frame = make_frame(
                static_cast<std::uint64_t>(local_index + 1), captured_at);
            frame.control_at = captured_at + std::chrono::milliseconds(3);
            frame.lock_active = true;
            frame.detections = {body_box(
                observed_center_x,
                frame.control_center_y + height * 0.15f,
                width, height)};
            const AimResult result = aim.process(frame);
            expect(result.status == AimStatus::SUCCESS &&
                       (local_index == 0 || result.has_target),
                   "a4da95fc 两自由度留出闭环除每段首个 tentative 样本外必须保留目标");
            if (!result.has_target) continue;
            expect_current_horizontal_base(
                result, "a4da95fc 两自由度留出闭环");

            if (result.has_command) {
                delayed_commands[delay_slot] = result.command.dx_counts;
                expect(aim.record_backend_completed_command(
                           frame.sequence,
                           frame.control_at + std::chrono::microseconds(100),
                           result.command.dx_counts,
                           result.command.dy_counts),
                       "a4da95fc 两自由度留出闭环必须写回同序列完成命令");
            }
            if (local_index < static_cast<std::size_t>(
                                  kWarmupSamplesPerSegment)) {
                continue;
            }

            const float error_x =
                result.target.base_aim_x - frame.control_center_x;
            const float error_direction_x = error_x > 0.0f
                ? 1.0f : (error_x < 0.0f ? -1.0f : 0.0f);
            absolute_errors.push_back(std::fabs(error_x));
            if (frame.control_center_x < result.target.matched_observation_x1 ||
                frame.control_center_x > result.target.matched_observation_x2) {
                ++crosshair_outside_x_frames;
            }
            if (std::fabs(error_x) > config.deadzone_pixels &&
                world_delta_x * error_x > 0.0f) {
                ++opening_target_motion_frames;
                if (error_direction_x *
                        result.control.feedforward_x_counts > 0.0f) {
                    ++opening_integral_aligned_frames;
                }
                if (error_direction_x *
                        result.control.modelled_response_x_counts > 0.0f) {
                    ++opening_modelled_response_frames;
                }
            }
            if (result.command.dx_counts != 0 &&
                result.command.dx_counts * error_x <= 0.0f) {
                ++command_direction_violations;
            }
            if (std::hypot(
                    static_cast<float>(result.command.dx_counts),
                    static_cast<float>(result.command.dy_counts)) >
                config.max_counts_per_frame + 0.001f) {
                ++command_limit_violations;
            }
            if (result.command.dy_counts != 0) {
                ++vertical_command_frames;
            }
        }
    }

    const auto percentile = [](std::vector<float> values, float ratio) {
        std::sort(values.begin(), values.end());
        const std::size_t index = static_cast<std::size_t>(std::clamp(
            ratio * static_cast<float>(values.size() - 1),
            0.0f, static_cast<float>(values.size() - 1)));
        return values[index];
    };
    const float error_p50 = percentile(absolute_errors, 0.50f);
    const float error_p95 = percentile(absolute_errors, 0.95f);
    const float maximum_error =
        *std::max_element(absolute_errors.begin(), absolute_errors.end());
    std::cout << "a4da95fc X 两自由度留出闭环: 误差 P50/P95/max="
              << error_p50 << "/" << error_p95 << "/" << maximum_error
              << "，X 出框=" << crosshair_outside_x_frames
              << "，opening/积分同向/目标响应="
              << opening_target_motion_frames << "/"
              << opening_integral_aligned_frames << "/"
              << opening_modelled_response_frames << '\n';
    // a64036c 原职责分配的同一固定留出红线为 4.38434/7.94678/
    // 12.6214 px、16 个 X 出框帧。阈值要求至少保留约 12% 的中位改善、
    // 约 7% 的尾部改善及约 31% 的出框改善，并确认两种维持职责均被消费。
    expect(error_p50 <= 3.85f && error_p95 <= 7.40f &&
               maximum_error <= 12.0f && crosshair_outside_x_frames <= 11 &&
               opening_target_motion_frames > 0 &&
               opening_integral_aligned_frames > 0 &&
               opening_modelled_response_frames > 0,
           "a4da95fc 两自由度 opening 职责分配必须实质降低最新 Physical "
           "X 中位/尾部滞后和出框，同时实际消费积分残差与目标响应；"
           "误差 P50/P95/max=" + std::to_string(error_p50) + "/" +
               std::to_string(error_p95) + "/" +
               std::to_string(maximum_error) +
               "，X 出框=" + std::to_string(crosshair_outside_x_frames) +
               "，opening/积分同向/目标响应=" +
               std::to_string(opening_target_motion_frames) + "/" +
               std::to_string(opening_integral_aligned_frames) + "/" +
               std::to_string(opening_modelled_response_frames));
    expect(command_direction_violations == 0 &&
               command_limit_violations == 0 && vertical_command_frames == 0,
           "a4da95fc 两自由度 X 实验不得改变方向、二维上限或冻结 Y，违规=" +
               std::to_string(command_direction_violations) + "/" +
               std::to_string(command_limit_violations) + "/" +
               std::to_string(vertical_command_frames));
}

void test_latest_automatic_tail_rejects_regressive_x_candidates() {
    using aim_x_latest_automatic_holdout_fixture::kMeasurementStart;
    using aim_x_latest_automatic_holdout_fixture::kInitialWorldCenterX;
    using aim_x_latest_automatic_holdout_fixture::kPlantDelayFrames;
    using aim_x_latest_automatic_holdout_fixture::kPlantPixelsPerCount;
    using aim_x_latest_automatic_holdout_fixture::kSamples;

    AimConfig config;
    config.high_confidence = 0.25f;
    config.low_confidence = 0.10f;
    config.min_confirmed_hits = 2;
    config.acquisition_range_percent = 90.0f;
    config.body_aim_height_ratio = 0.35f;
    config.body_aim_range_percent = 50.0f;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.400f;
    config.max_counts_per_frame = 14.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = false;

    Aim aim(config);
    std::array<int, kPlantDelayFrames> delayed_commands{};
    auto captured_at = std::chrono::steady_clock::now() +
        std::chrono::seconds(1);
    float world_center_x = kInitialWorldCenterX;
    float camera_background_x = 0.0f;
    std::vector<float> absolute_errors;
    int crosshair_outside_x_frames = 0;
    int longest_outside_x_streak = 0;
    int current_outside_x_streak = 0;
    int outside_quantization_zero_frames = 0;
    int command_direction_violations = 0;
    int command_limit_violations = 0;
    int vertical_command_frames = 0;
    std::string outside_trace;

    for (std::size_t index = 0; index < kSamples.size(); ++index) {
        const auto& sample = kSamples[index];
        const std::size_t delay_slot = index % delayed_commands.size();
        camera_background_x -=
            static_cast<float>(delayed_commands[delay_slot]) *
            kPlantPixelsPerCount;
        delayed_commands[delay_slot] = 0;
        if (index != 0) {
            captured_at += std::chrono::microseconds(sample.dt_microseconds);
        }
        world_center_x +=
            static_cast<float>(sample.world_delta_millipixels) / 1000.0f;
        const float width =
            static_cast<float>(sample.width_centipixels) / 100.0f;
        const float height =
            static_cast<float>(sample.height_centipixels) / 100.0f;
        const float observed_center_x =
            world_center_x + camera_background_x;

        AimFrame frame = make_frame(
            static_cast<std::uint64_t>(index + 1), captured_at);
        frame.control_at = captured_at + std::chrono::milliseconds(3);
        frame.lock_active = true;
        frame.detections = {body_box(
            observed_center_x,
            frame.control_center_y + height * 0.15f,
            width, height)};
        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS &&
                   (index == 0 || result.has_target),
               "772db8c9 automatic 尾段代理除首个 tentative 样本外必须保留目标");
        if (!result.has_target) continue;
        expect_current_horizontal_base(
            result, "772db8c9 automatic 尾段代理");

        if (result.has_command) {
            delayed_commands[delay_slot] = result.command.dx_counts;
            expect(aim.record_backend_completed_command(
                       frame.sequence,
                       frame.control_at + std::chrono::microseconds(100),
                       result.command.dx_counts,
                       result.command.dy_counts),
                   "772db8c9 automatic 尾段代理必须写回同序列完成命令");
        }
        if (index < kMeasurementStart) continue;

        const float error_x =
            result.target.base_aim_x - frame.control_center_x;
        absolute_errors.push_back(std::fabs(error_x));
        const bool outside_x =
            frame.control_center_x < result.target.matched_observation_x1 ||
            frame.control_center_x > result.target.matched_observation_x2;
        if (outside_x) {
            ++crosshair_outside_x_frames;
            ++current_outside_x_streak;
            longest_outside_x_streak = std::max(
                longest_outside_x_streak, current_outside_x_streak);
            if (result.control.quantization_zero_x) {
                ++outside_quantization_zero_frames;
            }
            outside_trace +=
                std::to_string(index) + ":e=" + std::to_string(error_x) +
                ",w=" + std::to_string(width) +
                ",P=" + std::to_string(
                    result.control.proportional_x_counts) +
                ",I=" + std::to_string(
                    result.control.feedforward_x_counts) +
                ",R=" + std::to_string(
                    result.control.modelled_response_x_counts) +
                ",F=" + std::to_string(
                    result.control.filtered_x_counts) +
                ",S=" + std::to_string(
                    result.control.shaped_x_counts) +
                ",C=" + std::to_string(result.command.dx_counts) + ";";
        } else {
            current_outside_x_streak = 0;
        }
        if (result.command.dx_counts != 0 &&
            result.command.dx_counts * error_x <= 0.0f) {
            ++command_direction_violations;
        }
        if (std::hypot(
                static_cast<float>(result.command.dx_counts),
                static_cast<float>(result.command.dy_counts)) >
            config.max_counts_per_frame + 0.001f) {
            ++command_limit_violations;
        }
        if (result.command.dy_counts != 0) {
            ++vertical_command_frames;
        }
    }

    const auto percentile = [](std::vector<float> values, float ratio) {
        std::sort(values.begin(), values.end());
        const std::size_t index = static_cast<std::size_t>(std::clamp(
            ratio * static_cast<float>(values.size() - 1),
            0.0f, static_cast<float>(values.size() - 1)));
        return values[index];
    };
    const float error_p50 = percentile(absolute_errors, 0.50f);
    const float error_p95 = percentile(absolute_errors, 0.95f);
    const float maximum_error =
        *std::max_element(absolute_errors.begin(), absolute_errors.end());
    std::cout << "772db8c9 automatic X 尾段代理: 误差 P50/P95/max="
              << error_p50 << "/" << error_p95 << "/" << maximum_error
              << "，X 出框/最长/量化零=" << crosshair_outside_x_frames
              << "/" << longest_outside_x_streak << "/"
              << outside_quantization_zero_frames << '\n';
    // 613c3ce 的固定代理基线为 3.588/6.864/9.715 px、5 个出框帧、
    // 最长 3 帧。该 fixture 不把尚未解决的 Physical 观察改写为 green；
    // 它只作为 deletion holdout，拒绝为改善其他 Run 而扩大当前尾段。
    expect(error_p50 <= 3.60f && error_p95 <= 6.90f &&
               maximum_error <= 9.80f && crosshair_outside_x_frames <= 5 &&
               longest_outside_x_streak <= 3,
           "772db8c9 automatic 固定尾段不得扩大连续 X 滞后和出框代理；"
           "该代理不替代缺失的同步 pixel/Physical 证据，误差 P50/P95/max=" +
               std::to_string(error_p50) + "/" +
               std::to_string(error_p95) + "/" +
               std::to_string(maximum_error) + "，出框/最长/量化零=" +
               std::to_string(crosshair_outside_x_frames) + "/" +
               std::to_string(longest_outside_x_streak) + "/" +
               std::to_string(outside_quantization_zero_frames) +
               "，trace=" + outside_trace);
    expect(outside_quantization_zero_frames == 0 &&
               command_direction_violations == 0 &&
               command_limit_violations == 0 && vertical_command_frames == 0,
           "772db8c9 automatic 尾段候选不得把出框归因给量化，也不得改变"
           "方向、二维上限或冻结 Y，违规=" +
               std::to_string(outside_quantization_zero_frames) + "/" +
               std::to_string(command_direction_violations) + "/" +
               std::to_string(command_limit_violations) + "/" +
               std::to_string(vertical_command_frames));
}

void test_latest_physical_pixel_holdout_rejects_regressive_x_candidates() {
    using aim_x_latest_pixel_holdout_fixture::kPlantDelayFrames;
    using aim_x_latest_pixel_holdout_fixture::kPlantPixelsPerCount;
    using aim_x_latest_pixel_holdout_fixture::kSamples;
    using aim_x_latest_pixel_holdout_fixture::kSegmentCount;
    using aim_x_latest_pixel_holdout_fixture::kSegmentSamples;
    using aim_x_latest_pixel_holdout_fixture::kWarmupSamplesPerSegment;

    AimConfig config;
    config.high_confidence = 0.25f;
    config.low_confidence = 0.10f;
    config.min_confirmed_hits = 2;
    config.acquisition_range_percent = 90.0f;
    config.body_aim_height_ratio = 0.35f;
    config.body_aim_range_percent = 50.0f;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.400f;
    config.max_counts_per_frame = 14.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = false;

    std::vector<float> absolute_errors;
    int crosshair_outside_x_frames = 0;
    int longest_outside_x_streak = 0;
    int outside_x_streak = 0;
    int outside_without_modelled_response_frames = 0;
    int outside_quantization_zero_frames = 0;
    int command_direction_violations = 0;
    int command_limit_violations = 0;
    int vertical_command_frames = 0;
    int nonzero_x_frames = 0;
    int missing_correction_frames = 0;
    int unsupported_m_frames = 0;

    for (int segment = 0; segment < kSegmentCount; ++segment) {
        Aim aim(config);
        std::array<int, kPlantDelayFrames> delayed_commands{};
        auto captured_at = std::chrono::steady_clock::now() +
            std::chrono::seconds(1);
        float world_center_x = 160.0f;
        float camera_background_x = 0.0f;
        outside_x_streak = 0;
        const std::size_t begin = static_cast<std::size_t>(
            segment * kSegmentSamples);
        const std::size_t end = begin + kSegmentSamples;

        for (std::size_t index = begin; index < end; ++index) {
            const auto& sample = kSamples[index];
            const std::size_t local_index = index - begin;
            expect(sample.reset == (local_index == 0),
                   "dbed788b 同步像素留出 fixture 必须显式标记四个固定时间窗");
            const std::size_t delay_slot =
                local_index % delayed_commands.size();
            camera_background_x -=
                static_cast<float>(delayed_commands[delay_slot]) *
                kPlantPixelsPerCount;
            delayed_commands[delay_slot] = 0;
            if (local_index != 0) {
                captured_at += std::chrono::microseconds(
                    sample.dt_microseconds);
            }
            world_center_x +=
                static_cast<float>(sample.world_delta_millipixels) /
                1000.0f;
            const float width =
                static_cast<float>(sample.width_centipixels) / 100.0f;
            const float height =
                static_cast<float>(sample.height_centipixels) / 100.0f;
            const float observed_center_x =
                world_center_x + camera_background_x;

            AimFrame frame = make_frame(
                static_cast<std::uint64_t>(local_index + 1), captured_at);
            frame.control_at = captured_at + std::chrono::milliseconds(3);
            frame.lock_active = true;
            frame.detections = {body_box(
                observed_center_x,
                frame.control_center_y + height * 0.15f,
                width, height)};
            const AimResult result = aim.process(frame);
            expect(result.status == AimStatus::SUCCESS &&
                       (local_index == 0 || result.has_target),
                   "dbed788b 同步像素留出闭环除每段首个 tentative 样本外必须保留目标");
            if (!result.has_target) continue;
            expect_current_horizontal_base(
                result, "dbed788b 同步像素留出闭环");

            if (result.has_command) {
                delayed_commands[delay_slot] = result.command.dx_counts;
                expect(aim.record_backend_completed_command(
                           frame.sequence,
                           frame.control_at + std::chrono::microseconds(100),
                           result.command.dx_counts,
                           result.command.dy_counts),
                       "dbed788b 同步像素留出必须写回同序列完成命令");
            }
            if (local_index < static_cast<std::size_t>(
                                  kWarmupSamplesPerSegment)) {
                continue;
            }

            const float error_x =
                result.target.base_aim_x - frame.control_center_x;
            absolute_errors.push_back(std::fabs(error_x));
            if (result.command.dx_counts != 0) ++nonzero_x_frames;
            expect(std::isfinite(result.control.shaped_x_counts) &&
                       std::isfinite(result.control.modelled_response_x_counts),
                   "公开实际PI/M与合量必须有限");
            if (!result.control.residual_background_role_x &&
                result.control.modelled_response_x_counts * error_x < 0.0f) {
                ++unsupported_m_frames;
            }
            const bool outside_x =
                frame.control_center_x <
                    result.target.matched_observation_x1 ||
                frame.control_center_x >
                    result.target.matched_observation_x2;
            if (outside_x) {
                ++crosshair_outside_x_frames;
                ++outside_x_streak;
                longest_outside_x_streak = std::max(
                    longest_outside_x_streak, outside_x_streak);
                if (std::fabs(
                        result.control.modelled_response_x_counts) <=
                    0.001f) {
                    ++outside_without_modelled_response_frames;
                    if (result.command.dx_counts * error_x <= 0.0f ||
                        result.control.shaped_x_counts * error_x <= 0.0f) {
                        ++missing_correction_frames;
                    }
                }
                if (result.control.quantization_zero_x) {
                    ++outside_quantization_zero_frames;
                }
            } else {
                outside_x_streak = 0;
            }
            if (result.command.dx_counts != 0 &&
                result.command.dx_counts * error_x <= 0.0f) {
                ++command_direction_violations;
            }
            if (std::hypot(
                    static_cast<float>(result.command.dx_counts),
                    static_cast<float>(result.command.dy_counts)) >
                config.max_counts_per_frame + 0.001f) {
                ++command_limit_violations;
            }
            if (result.command.dy_counts != 0) {
                ++vertical_command_frames;
            }
        }
    }

    const auto percentile = [](std::vector<float> values, float ratio) {
        std::sort(values.begin(), values.end());
        const std::size_t index = static_cast<std::size_t>(std::clamp(
            ratio * static_cast<float>(values.size() - 1),
            0.0f, static_cast<float>(values.size() - 1)));
        return values[index];
    };
    const float error_p50 = percentile(absolute_errors, 0.50f);
    const float error_p95 = percentile(absolute_errors, 0.95f);
    const float maximum_error =
        *std::max_element(absolute_errors.begin(), absolute_errors.end());
    std::cout << "dbed788b 同步像素 X 闭环: 误差 P50/P95/max="
              << error_p50 << "/" << error_p95 << "/" << maximum_error
              << "，X 出框/最长/model零/量化零="
              << crosshair_outside_x_frames << "/"
              << longest_outside_x_streak << "/"
              << outside_without_modelled_response_frames << "/"
              << outside_quantization_zero_frames << '\n';
    // 未改生产控制的固定基线为 3.682/7.466/13.229 px、出框 6、最长 3。
    // 当前数据尚不足以形成可执行 plant green，因此这里只冻结删除上界；
    // 后续候选仍需在本夹具和独立留出中成对改善，不能把“未回归”写成
    // Physical 通过。
    expect(error_p50 <= 3.70f && error_p95 <= 7.50f &&
               maximum_error <= 13.30f &&
               crosshair_outside_x_frames <= 6 &&
               longest_outside_x_streak <= 3,
           "dbed788b 同步像素固定留出不得回归 X 中位/尾部滞后或连续"
           "出框；误差 P50/P95/max=" +
               std::to_string(error_p50) + "/" +
               std::to_string(error_p95) + "/" +
               std::to_string(maximum_error) + "，出框/最长/model零=" +
               std::to_string(crosshair_outside_x_frames) + "/" +
               std::to_string(longest_outside_x_streak) + "/" +
               std::to_string(outside_without_modelled_response_frames));
    expect(nonzero_x_frames > 0 && missing_correction_frames == 0 &&
               unsupported_m_frames == 0 &&
               outside_quantization_zero_frames == 0 &&
               command_direction_violations == 0 &&
               command_limit_violations == 0 && vertical_command_frames == 0,
           "dbed788b 同步像素 X 候选不得新增 modelled-response 空洞、"
           "量化空洞，也不得改变方向、二维上限或冻结 Y，违规=" +
               std::to_string(outside_without_modelled_response_frames) +
               "/" +
               std::to_string(outside_quantization_zero_frames) + "/" +
               std::to_string(command_direction_violations) + "/" +
               std::to_string(command_limit_violations) + "/" +
               std::to_string(vertical_command_frames));
}

// 公共结果逐成员比较；profile仅为非确定的程序运行耗时，不参与控制合同。
bool same_current_edge_public_output(const AimResult& a, const AimResult& b) {
    return
        a.status == b.status &&
        a.has_target == b.has_target &&
        a.has_command == b.has_command &&
        a.acquisition_range_radius == b.acquisition_range_radius &&
        a.active_range_radius == b.active_range_radius &&
        a.range_locked == b.range_locked &&
        a.range_allows_control == b.range_allows_control &&
        a.target.track_id == b.target.track_id &&
        a.target.state == b.target.state &&
        a.target.x1 == b.target.x1 &&
        a.target.y1 == b.target.y1 &&
        a.target.x2 == b.target.x2 &&
        a.target.y2 == b.target.y2 &&
        a.target.matched_observation_valid == b.target.matched_observation_valid &&
        a.target.matched_observation_x1 == b.target.matched_observation_x1 &&
        a.target.matched_observation_y1 == b.target.matched_observation_y1 &&
        a.target.matched_observation_x2 == b.target.matched_observation_x2 &&
        a.target.matched_observation_y2 == b.target.matched_observation_y2 &&
        a.target.matched_observation_head_only == b.target.matched_observation_head_only &&
        a.target.matched_observation_aim_from_head == b.target.matched_observation_aim_from_head &&
        a.target.base_aim_x == b.target.base_aim_x &&
        a.target.base_aim_y == b.target.base_aim_y &&
        a.target.delay_compensated_aim_x == b.target.delay_compensated_aim_x &&
        a.target.delay_compensated_aim_y == b.target.delay_compensated_aim_y &&
        a.target.prediction_aim_x == b.target.prediction_aim_x &&
        a.target.prediction_aim_y == b.target.prediction_aim_y &&
        a.target.aim_x == b.target.aim_x &&
        a.target.aim_y == b.target.aim_y &&
        a.target.velocity_x == b.target.velocity_x &&
        a.target.velocity_y == b.target.velocity_y &&
        a.target.lead_x == b.target.lead_x &&
        a.target.lead_y == b.target.lead_y &&
        a.target.delay_compensation_x == b.target.delay_compensation_x &&
        a.target.delay_compensation_y == b.target.delay_compensation_y &&
        a.target.delay_compensation_ms_x == b.target.delay_compensation_ms_x &&
        a.target.delay_compensation_ms_y == b.target.delay_compensation_ms_y &&
        a.target.delay_compensation_ms == b.target.delay_compensation_ms &&
        a.target.observation_age_ms == b.target.observation_age_ms &&
        a.target.confidence == b.target.confidence &&
        a.target.lead_active == b.target.lead_active &&
        a.target.delay_compensation_active == b.target.delay_compensation_active &&
        a.target.predicted == b.target.predicted &&
        a.control.evaluated == b.control.evaluated &&
        a.control.controller_dt_ms == b.control.controller_dt_ms &&
        a.control.proportional_x_counts == b.control.proportional_x_counts &&
        a.control.feedforward_x_counts == b.control.feedforward_x_counts &&
        a.control.desired_before_reverse_x_counts == b.control.desired_before_reverse_x_counts &&
        a.control.desired_x_counts == b.control.desired_x_counts &&
        a.control.filtered_x_counts == b.control.filtered_x_counts &&
        a.control.shaped_x_counts == b.control.shaped_x_counts &&
        a.control.residual_before_quantization_x_counts == b.control.residual_before_quantization_x_counts &&
        a.control.delayed_command_x_counts == b.control.delayed_command_x_counts &&
        a.control.pending_net_x_counts == b.control.pending_net_x_counts &&
        a.control.pending_absolute_x_counts == b.control.pending_absolute_x_counts &&
        a.control.modelled_response_x_counts == b.control.modelled_response_x_counts &&
        a.control.observer_phase_command_x_counts == b.control.observer_phase_command_x_counts &&
        a.control.observer_consistency_weight_x == b.control.observer_consistency_weight_x &&
        a.control.reverse_output_direction_x == b.control.reverse_output_direction_x &&
        a.control.reverse_evidence_ratio_seconds_x == b.control.reverse_evidence_ratio_seconds_x &&
        a.control.reverse_position_ratio_seconds_x == b.control.reverse_position_ratio_seconds_x &&
        a.control.reverse_position_peak_error_x == b.control.reverse_position_peak_error_x &&
        a.control.reverse_translation_seconds_x == b.control.reverse_translation_seconds_x &&
        a.control.reverse_translation_raw_left_x_roi_pixels == b.control.reverse_translation_raw_left_x_roi_pixels &&
        a.control.reverse_translation_raw_right_x_roi_pixels == b.control.reverse_translation_raw_right_x_roi_pixels &&
        a.control.reverse_translation_raw_common_x_roi_pixels == b.control.reverse_translation_raw_common_x_roi_pixels &&
        a.control.reverse_translation_control_evidence_x == b.control.reverse_translation_control_evidence_x &&
        a.control.reverse_translation_gap_seconds_x == b.control.reverse_translation_gap_seconds_x &&
        a.control.reverse_deformation_seconds_x == b.control.reverse_deformation_seconds_x &&
        a.control.reverse_required_evidence_ratio_seconds_x == b.control.reverse_required_evidence_ratio_seconds_x &&
        a.control.reverse_required_position_ratio_seconds_x == b.control.reverse_required_position_ratio_seconds_x &&
        a.control.reverse_probe_direction_x == b.control.reverse_probe_direction_x &&
        a.control.reverse_probe_age_ms_x == b.control.reverse_probe_age_ms_x &&
        a.control.reverse_translation_reset_reason_x == b.control.reverse_translation_reset_reason_x &&
        a.control.pending_positive_x == b.control.pending_positive_x &&
        a.control.pending_negative_x == b.control.pending_negative_x &&
        a.control.reverse_candidate_x == b.control.reverse_candidate_x &&
        a.control.reverse_previous_direction_pending_x == b.control.reverse_previous_direction_pending_x &&
        a.control.reverse_partial_semantics_transition_x == b.control.reverse_partial_semantics_transition_x &&
        a.control.reverse_deformation_active_x == b.control.reverse_deformation_active_x &&
        a.control.reverse_evidence_ready_x == b.control.reverse_evidence_ready_x &&
        a.control.reverse_translation_fresh_evidence_x == b.control.reverse_translation_fresh_evidence_x &&
        a.control.reverse_translation_ready_x == b.control.reverse_translation_ready_x &&
        a.control.reverse_position_ready_x == b.control.reverse_position_ready_x &&
        a.control.reverse_position_improvement_reset_x == b.control.reverse_position_improvement_reset_x &&
        a.control.reverse_gate_blocked_x == b.control.reverse_gate_blocked_x &&
        a.control.reverse_probe_active_x == b.control.reverse_probe_active_x &&
        a.control.reverse_probe_limited_x == b.control.reverse_probe_limited_x &&
        a.control.pending_inventory_hold_blocked_x == b.control.pending_inventory_hold_blocked_x &&
        a.control.deadzone_quiet == b.control.deadzone_quiet &&
        a.control.shaper_direction_reset_x == b.control.shaper_direction_reset_x &&
        a.control.post_alignment_sign_change_blocked_x == b.control.post_alignment_sign_change_blocked_x &&
        a.control.post_alignment_growth_limited_x == b.control.post_alignment_growth_limited_x &&
        a.control.closing_response_tapered_x == b.control.closing_response_tapered_x &&
        a.control.integer_direction_blocked_x == b.control.integer_direction_blocked_x &&
        a.control.command_sign_change_blocked_x == b.control.command_sign_change_blocked_x &&
        a.control.quantization_zero_x == b.control.quantization_zero_x &&
        a.command.sequence == b.command.sequence &&
        a.command.captured_at == b.command.captured_at &&
        a.command.dx_counts == b.command.dx_counts &&
        a.command.dy_counts == b.command.dy_counts;
}

void test_current_same_center_edge_perturbation_preserves_x_maintenance() {
    using namespace aim_x_edge_continuity_replay_fixture;
    AimConfig config;
    config.person_class_ids = {0, 2};
    config.head_class_ids = {1, 3};
    config.high_confidence = 0.25f;
    config.low_confidence = 0.100000001f;
    config.min_confirmed_hits = 2;
    config.max_lost_frames = 8;
    config.min_iou = 0.100000001f;
    config.max_center_distance = 0.25f;
    config.switch_margin = 0.200000003f;
    config.switch_confirm_frames = 3;
    config.switch_cooldown_frames = 5;
    config.acquisition_range_percent = 90.0f;
    config.body_aim_height_ratio = 0.349999994f;
    config.body_aim_range_percent = 50.0f;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.474999994f;
    config.counts_per_pixel_x = 0.425000012f;
    config.counts_per_pixel_y = 0.400000006f;
    config.max_counts_per_frame = 14.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = false;
    config.max_prediction_lead_percent = 35.0f;
    config.predicted_gain = 0.5f;
    Aim original(config), opposed(config), zero(config);
    std::array<Aim*, 3> branches{&original, &opposed, &zero};
    const auto at = [](std::int64_t ns) {
        return std::chrono::steady_clock::time_point(
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::nanoseconds(ns)));
    };
    const auto same_detection = [](const Detection& a, const Detection& b) {
        return a.x1 == b.x1 && a.y1 == b.y1 && a.x2 == b.x2 &&
               a.y2 == b.y2 && a.confidence == b.confidence && a.class_id == b.class_id;
    };
    int prefix_rows = 0, edge_rows = 0;
    float previous_body_left = 0.0f;
    bool previous_body_valid = false;
    for (const auto& sample : kSamples) {
        if (sample.clock_reset) for (Aim* branch : branches) branch->reset();
        AimFrame frame;
        frame.sequence = sample.sequence;
        frame.captured_at = at(sample.observation_ns);
        frame.control_at = at(sample.control_ns);
        frame.roi_width = 320; frame.roi_height = 320;
        frame.control_center_x = 160.0f; frame.control_center_y = 160.0f;
        frame.source_pixels_per_roi_pixel_x = 1.0f;
        frame.source_pixels_per_roi_pixel_y = 1.0f;
        frame.lock_active = sample.lock_active;
        int body_index = -1;
        for (int i = 0; i < sample.detection_count; ++i) {
            const Detection& detection = sample.detections[static_cast<std::size_t>(i)];
            frame.detections.push_back(detection);
            if (detection.class_id == 0 || detection.class_id == 2) body_index = i;
        }
        std::array<AimFrame, 3> frames{frame, frame, frame};
        if (sample.sequence == 2012) {
            ++edge_rows;
            expect(previous_body_valid && body_index >= 0,
                   "实际微扰窗必须具有相邻原body观测");
            if (!previous_body_valid || body_index < 0) return;
            const auto bi = static_cast<std::size_t>(body_index);
            const Detection& body = frame.detections[bi];
            const float delta = body.x1 - previous_body_left;
            expect(delta > 0.0f && 2.0f * delta < 0.001f,
                   "原左边正位移与反事实扰动均须小于千分之一像素");
            for (std::size_t branch = 1; branch < frames.size(); ++branch) {
                Detection& changed = frames[branch].detections[bi];
                const float shift = (branch == 1 ? 2.0f : 1.0f) * delta;
                changed.x1 -= shift;
                changed.x2 += shift;
                expect(std::fabs(changed.x1 - body.x1) < 0.001f &&
                           std::fabs(changed.x2 - body.x2) < 0.001f &&
                           changed.x1 + changed.x2 == body.x1 + body.x2 &&
                           changed.y1 == body.y1 && changed.y2 == body.y2 &&
                           changed.confidence == body.confidence && changed.class_id == body.class_id,
                       "微扰仅改变body两条横边且中心、纵向、置信和类别保持");
                for (std::size_t i = 0; i < frame.detections.size(); ++i) {
                    if (i != bi) expect(same_detection(frame.detections[i], frames[branch].detections[i]),
                                        "头部及其它检测必须逐字段保持原输入");
                }
            }
            expect(frames[1].detections[bi].x1 < previous_body_left &&
                       frames[2].detections[bi].x1 == previous_body_left,
                   "浮点输入须分别构成负边与精确零边");
        }
        std::array<AimResult, 3> results;
        for (std::size_t branch = 0; branch < branches.size(); ++branch) {
            results[branch] = branches[branch]->process(frames[branch]);
            const auto& result = results[branch];
            expect(result.status == AimStatus::SUCCESS,
                   "实际边缘前缀每个公开输入均须成功处理");
            if (result.has_command) {
                expect(branches[branch]->record_backend_completed_command(sample.sequence,
                           at(sample.control_ns + sample.backend_offset_ns),
                           sample.lock_active ? result.command.dx_counts : 0,
                           sample.lock_active ? result.command.dy_counts : 0),
                       "每支仅确认自身请求，不借原counts伪造历史");
            }
            if (sample.pixel_matched) record_historical_y(sample.sequence, result.command.dy_counts, sample.expected_dy, "实际微扰前缀保持精确像素范围原Y请求");
            const float error = result.target.base_aim_x - frame.control_center_x;
            expect((!result.has_target || result.command.dx_counts * error >= 0.0f) &&
                       std::hypot(static_cast<float>(result.command.dx_counts),
                                  static_cast<float>(result.command.dy_counts)) <= 14.0f,
                   "实际微扰前缀不得违反当前方向或二维14上限");
        }
        if (sample.sequence < 2012) {
            ++prefix_rows;
            expect(same_current_edge_public_output(results[0], results[1]) &&
                       same_current_edge_public_output(results[0], results[2]),
                   "微扰前完整公开输出必须保持相同真实历史");
        } else {
            const auto& a = results[0];
            expect(a.control.reverse_translation_raw_left_x_roi_pixels > 0.0f &&
                       results[1].control.reverse_translation_raw_left_x_roi_pixels < 0.0f &&
                       results[2].control.reverse_translation_raw_left_x_roi_pixels == 0.0f,
                   "公开原始边必须分别进入正、负和精确零端点");
            for (std::size_t branch = 0; branch < results.size(); ++branch) {
                const auto& b = results[branch];
                expect(b.has_target && !b.target.predicted && b.control.evaluated &&
                           b.target.track_id == a.target.track_id &&
                           b.control.reverse_translation_raw_right_x_roi_pixels > 0.0f &&
                           b.control.modelled_response_x_counts > 0.0f,
                       "实际窗口保持有效同一目标、右边正向和非零同向维护");
                expect(b.target.base_aim_x == a.target.base_aim_x &&
                           b.target.base_aim_y == a.target.base_aim_y &&
                           b.target.y1 == a.target.y1 && b.target.y2 == a.target.y2 &&
                           std::fabs(b.target.x1-a.target.x1) < 0.001f &&
                           std::fabs(b.target.x2-a.target.x2) < 0.001f &&
                           b.command.dx_counts == a.command.dx_counts &&
                           b.command.dy_counts == a.command.dy_counts,
                       "当前base和纵向保持，输出框仅有微小宽度扰动，整数不冒称提前");
                expect(b.control.delayed_command_x_counts == 0.0f &&
                           b.control.pending_net_x_counts == a.control.pending_net_x_counts &&
                           b.control.pending_absolute_x_counts == a.control.pending_absolute_x_counts &&
                           b.control.residual_before_quantization_x_counts == a.control.residual_before_quantization_x_counts,
                       "当前相机输入须为零，库存和量化历史须相同");
                expect(std::fabs(b.control.proportional_x_counts-a.control.proportional_x_counts) < 0.0001f &&
                           std::fabs(b.control.feedforward_x_counts-a.control.feedforward_x_counts) < 0.0001f &&
                           std::fabs(b.control.filtered_x_counts-a.control.filtered_x_counts) < 0.0001f &&
                           std::fabs(b.control.desired_before_reverse_x_counts-a.control.desired_before_reverse_x_counts) < 0.0001f,
                       "当前PI差须远小于维护连续性宽容界限");
            }
            // .01counts冻结自原公开微扰诊断，非候选区间/私有速度公式。
            expect(std::fabs(a.control.modelled_response_x_counts-results[1].control.modelled_response_x_counts) <= 0.01f,
                   "微小同中心正负边扰动不得产生有限维护跳变");
            expect(std::fabs(a.control.modelled_response_x_counts-results[2].control.modelled_response_x_counts) <= 0.01f,
                   "微小同中心正零边扰动不得产生有限维护跳变");
            std::cout << "当前边缘F 正/负/零=" << a.control.modelled_response_x_counts << "/"
                      << results[1].control.modelled_response_x_counts << "/"
                      << results[2].control.modelled_response_x_counts << " q=" << a.command.dx_counts << '\n';
        }
        previous_body_valid = body_index >= 0;
        if (previous_body_valid) previous_body_left = frame.detections[static_cast<std::size_t>(body_index)].x1;
    }
    expect(prefix_rows == 1975 && edge_rows == 1,
           "须完整消费1976行真实前缀并唯一覆盖微扰窗，禁止空覆盖");
}

void test_current_nearcenter_position_tail_preserves_maintenance() {
    using namespace aim_x_position_tail_replay_fixture;
    AimConfig config;
    config.person_class_ids = {0, 2};
    config.head_class_ids = {1, 3};
    config.high_confidence = 0.25f;
    config.low_confidence = 0.1f;
    config.min_confirmed_hits = 2;
    config.max_lost_frames = 8;
    config.min_iou = 0.1f;
    config.max_center_distance = 0.25f;
    config.switch_margin = 0.2f;
    config.switch_confirm_frames = 3;
    config.switch_cooldown_frames = 5;
    config.acquisition_range_percent = 90.0f;
    config.body_aim_height_ratio = 0.35f;
    config.body_aim_range_percent = 50.0f;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.4f;
    config.max_counts_per_frame = 14.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = false;
    config.max_prediction_lead_percent = 35.0f;
    config.predicted_gain = 0.5f;
    Aim aim(config);
    const auto at = [](std::int64_t ns) {
        return std::chrono::steady_clock::time_point(
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::nanoseconds(ns)));
    };
    float prior_integral_peak = 0.0f;
    int history_rows = 0, opening_rows = 0, nearcenter_rows = 0;
    for (const auto& sample : kSamples) {
        if (sample.clock_reset) aim.reset();
        auto frame = make_frame(sample.sequence, at(sample.observation_ns));
        frame.control_at = at(sample.control_ns);
        frame.lock_active = sample.lock_active;
        frame.source_pixels_per_roi_pixel_x = 1.0f;
        frame.source_pixels_per_roi_pixel_y = 1.0f;
        for (int index = 0; index < sample.detection_count; ++index) {
            frame.detections.push_back(sample.detections[static_cast<std::size_t>(index)]);
        }
        const auto result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS,
               "当前实际位置尾部前缀必须正常处理每个公开输入");
        if (result.has_command) {
            expect(aim.record_backend_completed_command(
                       frame.sequence, at(sample.control_ns + sample.backend_offset_ns),
                       frame.lock_active ? result.command.dx_counts : 0,
                       frame.lock_active ? result.command.dy_counts : 0),
                   "当前位置尾部回归只确认本分支自身请求");
        }
        if (sample.pixel_matched) {
            record_historical_y(sample.sequence, result.command.dy_counts, sample.expected_dy, "当前位置尾部回归必须保持精确像素范围原Y请求");
        }
        const float error = result.target.base_aim_x - frame.control_center_x;
        expect((!result.has_target || result.command.dx_counts * error >= 0.0f) &&
                   std::hypot(static_cast<float>(result.command.dx_counts),
                              static_cast<float>(result.command.dy_counts)) <= 14.0f,
               "位置尾部回归不得违反当前方向或既有二维上限");
        if (sample.sequence >= 3318 && sample.sequence <= 3322) {
            expect(frame.lock_active && result.control.evaluated &&
                       result.target.track_id != 0 && error < -config.deadzone_pixels &&
                       result.control.feedforward_x_counts < 0.0f,
                   "进入近中心前必须已有同方向的积分维持预算");
            prior_integral_peak = std::max(prior_integral_peak,
                std::fabs(result.control.feedforward_x_counts));
            ++history_rows;
        }
        if (sample.sequence == 3318 || sample.sequence == 3320 || sample.sequence == 3321) {
            const float left = result.control.reverse_translation_raw_left_x_roi_pixels;
            const float right = result.control.reverse_translation_raw_right_x_roi_pixels;
            expect(left < 0.0f && right < 0.0f &&
                       result.control.proportional_x_counts < 0.0f && error < 0.0f,
                   "位置负控必须仍有同向共同位移和新的P校正输入");
            // 源P同向不代表执行P同向：已发而尚未进入图像的库存可能已覆盖位置。
            // 仍有同向执行缺口的两条负控继续保留原整数请求；库存越过当前位置
            // 时验证非零同向输出及预算收缩，不能要求重复支付旧画面中的位置差。
            const bool execution_opposes_source =
                result.control.execution_proportional_x_counts *
                    result.control.proportional_x_counts < 0.0f;
            expect(execution_opposes_source
                       ? result.control.execution_unseen_command_x_counts * error > 0.0f &&
                             result.command.dx_counts * error > 0.0f &&
                             std::abs(result.command.dx_counts) <= std::abs(sample.expected_dx)
                       : result.command.dx_counts == sample.expected_dx,
                   "当前追赶须按执行位置缺口和未见库存支付，sequence=" +
                       std::to_string(sample.sequence) + "，当前/历史=" +
                       std::to_string(result.command.dx_counts) + "/" +
                       std::to_string(sample.expected_dx) + "，源P/执行P/库存=" +
                       std::to_string(result.control.proportional_x_counts) + "/" +
                       std::to_string(result.control.execution_proportional_x_counts) + "/" +
                       std::to_string(result.control.execution_unseen_command_x_counts));
            ++opening_rows;
        }
        if (sample.sequence != 3323) continue;
        ++nearcenter_rows;
        expect(history_rows == 5 && prior_integral_peak > 0.0f &&
                   frame.lock_active && result.control.evaluated &&
                   error < 0.0f && std::fabs(error) <= config.deadzone_pixels &&
                   result.control.proportional_x_counts == 0.0f &&
                   result.control.observer_phase_command_x_counts == 0.0f &&
                   result.control.feedforward_x_counts < 0.0f &&
                   result.control.residual_role_x &&
                   std::isfinite(result.control.execution_proportional_x_counts) &&
                   std::fabs(result.control.desired_before_reverse_x_counts -
                       result.control.execution_proportional_x_counts -
                       result.control.feedforward_x_counts) <= 0.0001f,
               "实际近中心源P为零时，仍必须以执行P与残差解释当前请求");
        // 界限来自同一前缀已存在的公开积分范围，不复制内部预算公式或固定q。
        expect(std::fabs(result.control.filtered_x_counts) <= prior_integral_peak,
               "新位置输入已归零时，不应继续保留超出既有积分维持范围的位置尾部");
        expect(result.has_command && result.command.dx_counts * error > 0.0f,
               "缩减旧位置尾部仍须保留同方向整数维持请求");
        std::cout << "3dda近中心：历史积分峰值=" << prior_integral_peak
                  << " 当前filtered=" << result.control.filtered_x_counts
                  << " q=" << result.command.dx_counts << "\n";
    }
    expect(history_rows == 5 && opening_rows == 3 && nearcenter_rows == 1,
           "真实位置尾部回归必须完整覆盖历史、opening负控与近中心窗");
}

void test_position_tail_lifecycle_matches_fresh_tracking() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.max_lost_frames = 3;
    config.acquisition_range_percent = 100.0f;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.475f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.4f;
    config.max_counts_per_frame = 14.0f;
    config.body_aim_height_ratio = 0.5f;
    config.enable_prediction = false;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    const auto base = std::chrono::steady_clock::time_point(std::chrono::seconds(100));
    const auto confirm = [](Aim& aim, const AimFrame& frame, const AimResult& result) {
        if (result.has_command) {
            expect(aim.record_backend_completed_command(frame.sequence,
                       frame.control_at + std::chrono::microseconds(100),
                       result.command.dx_counts, result.command.dy_counts),
                   "生命周期对照只确认本实例请求");
        }
    };
    // reset/配置重建仍与冷实例对照；完整丢失须在相同持锁接管阶段
    // 比较有/无旧积分的实例，验证状态清理，而非要求绕过新目标过渡。
    for (int transition = 0; transition < 3; ++transition) {
        Aim used(config);
        bool integral_seen = false;
        for (int index = 0; index < 40; ++index) {
            auto frame = make_frame(index + 1, base + std::chrono::milliseconds(index * 4));
            frame.control_at = frame.captured_at + std::chrono::milliseconds(1);
            frame.lock_active = true;
            frame.detections = {body(140.0f, 160.0f)};
            const auto result = used.process(frame);
            integral_seen = integral_seen || result.control.feedforward_x_counts < 0.0f;
            confirm(used, frame, result);
        }
        expect(integral_seen, "状态切换前必须先建立积分维持历史");
        AimConfig active_config = config;
        if (transition == 0) {
            used.reset();
        } else if (transition == 1) {
            // Aim无原位配置变更接口；Runtime通过重建实例应用新配置。
            active_config.enable_delay_compensation = false;
            used = Aim(active_config);
        } else {
            for (int index = 0; index <= config.max_lost_frames; ++index) {
                auto empty = make_frame(50 + index,
                    base + std::chrono::milliseconds(200 + index * 4));
                empty.control_at = empty.captured_at + std::chrono::milliseconds(1);
                empty.lock_active = true;
                const auto result = used.process(empty);
                expect(!result.has_command,
                       "预测关闭的丢帧段不得释放旧位置或积分请求");
                if (index == config.max_lost_frames) {
                    expect(!result.has_target, "完整丢失对照必须确实走到目标移除");
                }
            }
        }
        Aim fresh(active_config);
        if (transition == 2) {
            auto centered = make_frame(1, base);
            centered.control_at = centered.captured_at + std::chrono::milliseconds(1);
            centered.lock_active = true;
            centered.detections = {body(160.0f, 160.0f)};
            const auto seed = fresh.process(centered);
            expect(seed.has_target && !seed.has_command,
                   "清洁对照只建立持锁身份，不积累旧方向输出");
            for (int index = 0; index <= config.max_lost_frames; ++index) {
                auto empty = make_frame(50 + index,
                    base + std::chrono::milliseconds(200 + index * 4));
                empty.control_at = empty.captured_at + std::chrono::milliseconds(1);
                empty.lock_active = true;
                const auto cleared = fresh.process(empty);
                expect(!cleared.has_command, "清洁对照空窗不产生输出");
                if (index == config.max_lost_frames)
                    expect(!cleared.has_target, "清洁对照同样经过完整丢失");
            }
        }
        for (int index = 0; index < 32; ++index) {
            auto frame = make_frame(100 + index,
                base + std::chrono::seconds(2) + std::chrono::milliseconds(index * 4));
            frame.control_at = frame.captured_at + std::chrono::milliseconds(1);
            frame.lock_active = true;
            frame.detections = {body(index < 8 ? 148.0f : 159.0f, 160.0f)};
            const auto after = used.process(frame);
            const auto reference = fresh.process(frame);
            confirm(used, frame, after);
            confirm(fresh, frame, reference);
            expect(after.has_target == reference.has_target &&
                       after.has_command == reference.has_command &&
                       after.command.dx_counts == reference.command.dx_counts &&
                       after.command.dy_counts == reference.command.dy_counts &&
                       after.control.filtered_x_counts == reference.control.filtered_x_counts &&
                       after.control.feedforward_x_counts == reference.control.feedforward_x_counts &&
                       after.control.modelled_response_x_counts == reference.control.modelled_response_x_counts,
                   "reset/配置重建/完整丢失后的位置尾部状态须与同阶段清洁实例逐帧等价，transition=" +
                       std::to_string(transition) + " frame=" + std::to_string(index));
        }
    }
}

void test_delayed_tracking_original_half_gain_conservation() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.smoothing = 1.0f;
    config.counts_per_pixel_x = 0.05f;
    config.counts_per_pixel_y = 0.40f;
    config.max_counts_per_frame = 14.0f;
    config.acquisition_range_percent = 150.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 15.0f;
    config.max_delay_compensation_ms = 44.0f;
    config.max_delay_compensation_percent = 15.0f;
    config.enable_prediction = false;
    Aim aim(config);
    auto control_at =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    std::uint64_t sequence = 1;

    struct Phase {
        float shaped_sum = 0.0f;
        int command_sum = 0;
        int nonzero_commands = 0;
        int opposite_commands = 0;
        int nonzero_y_commands = 0;
        bool all_requests_subcount = true;
    };
    const auto run_phase = [&](float control_center_x, float direction) {
        Phase phase;
        for (int index = 0; index < 80; ++index) {
            AimFrame frame = make_frame(sequence++, control_at);
            control_at += std::chrono::microseconds(4167);
            frame.control_at = frame.captured_at +
                std::chrono::milliseconds(1);
            frame.control_center_x = control_center_x;
            frame.control_center_y = 160.0f;
            frame.lock_active = true;
            frame.detections = {body(160.0f, 172.0f)};
            const AimResult result = aim.process(frame);
            expect(result.status == AimStatus::SUCCESS && result.has_target &&
                       result.control.evaluated,
                   "tracking 亚计数量化回归必须逐帧经公开 Aim seam 求值");
            if (!result.has_target || !result.control.evaluated) continue;

            const float shaped_x = result.control.shaped_x_counts;
            const int command_x = result.has_command
                ? result.command.dx_counts : 0;
            const int command_y = result.has_command
                ? result.command.dy_counts : 0;
            if (std::fabs(shaped_x) > 0.001f) {
                phase.shaped_sum += shaped_x;
                phase.command_sum += command_x;
                phase.all_requests_subcount =
                    phase.all_requests_subcount &&
                    std::fabs(shaped_x) < 0.5f;
            }
            if (command_x != 0) ++phase.nonzero_commands;
            if (command_x * direction < 0.0f) ++phase.opposite_commands;
            if (command_y != 0) ++phase.nonzero_y_commands;
            if (result.has_command) {
                expect(aim.record_backend_completed_command(
                           frame.sequence,
                           frame.control_at + std::chrono::microseconds(100),
                           result.command.dx_counts,
                           result.command.dy_counts),
                       "tracking 亚计数量化回归必须写回同序列整数完成命令");
            }
        }
        return phase;
    };

    const Phase positive = run_phase(159.0f, 1.0f);
    const Phase negative = run_phase(161.0f, -1.0f);
    expect(std::isfinite(positive.shaped_sum) && std::isfinite(negative.shaped_sum) &&
               positive.nonzero_commands > 0 &&
               negative.nonzero_commands > 0 &&
               positive.opposite_commands == 0 &&
               negative.opposite_commands == 0 &&
               positive.nonzero_y_commands == 0 &&
               negative.nonzero_y_commands == 0 &&
               std::fabs(positive.shaped_sum - positive.command_sum) < 0.5f &&
               std::fabs(negative.shaped_sum - negative.command_sum) < 0.5f,
           "prediction-off tracking 的同向亚计数 X 请求必须按最近整数跨帧"
           "分摊，换向不得继承旧向整数命令，且 Y 必须逐帧保持零；"
           "正向请求/命令/脉冲/反向/Y=" +
               std::to_string(positive.shaped_sum) + "/" +
               std::to_string(positive.command_sum) + "/" +
               std::to_string(positive.nonzero_commands) + "/" +
               std::to_string(positive.opposite_commands) + "/" +
               std::to_string(positive.nonzero_y_commands) +
               "，负向=" + std::to_string(negative.shaped_sum) + "/" +
               std::to_string(negative.command_sum) + "/" +
               std::to_string(negative.nonzero_commands) + "/" +
               std::to_string(negative.opposite_commands) + "/" +
               std::to_string(negative.nonzero_y_commands));

    for (int index = 0; index < 4; ++index) {
        AimFrame frame = make_frame(sequence++, control_at);
        control_at += std::chrono::microseconds(4167);
        frame.control_at = frame.captured_at +
            std::chrono::milliseconds(1);
        frame.control_center_x = 160.0f;
        frame.control_center_y = 160.0f;
        frame.lock_active = true;
        frame.detections = {body(160.0f, 172.0f)};
        const AimResult result = aim.process(frame);
        expect(result.status == AimStatus::SUCCESS && result.has_target &&
                   !result.has_command &&
                   std::fabs(
                       result.control.residual_before_quantization_x_counts) <
                       0.001f,
               "tracking X 到达零误差后必须立即清空量化残余，不能形成"
               "静态周期 1-count 命令");
    }
}

void test_weapon_class_head_preference() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.body_aim_height_ratio = 0.5f;
    const auto base = std::chrono::steady_clock::now();
    const auto make = [&](std::uint64_t sequence, AimFrame::PreferredPart part,
                          bool with_body, bool with_head) {
        AimFrame frame = make_frame(
            sequence, base + std::chrono::milliseconds(sequence));
        frame.observation_epoch = 1;
        frame.preferred_part = part;
        if (with_body) frame.detections.push_back(body_box(150.0f, 150.0f, 80.0f, 160.0f));
        if (with_head) frame.detections.push_back(head(150.0f, 90.0f));
        return frame;
    };
    {
        Aim aim(config);
        const auto result = aim.process(
            make(1, AimFrame::PreferredPart::HEAD, true, true));
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "手枪头偏好双框必须产生目标");
        expect(std::fabs(result.target.base_aim_y - 90.0f) < 4.0f,
               "头偏好基础瞄点必须接近头中心");
    }
    {
        Aim aim(config);
        const auto result = aim.process(
            make(1, AimFrame::PreferredPart::BODY, true, true));
        expect(result.status == AimStatus::SUCCESS && result.has_target,
               "身体偏好双框必须产生目标");
        expect(std::fabs(result.target.base_aim_y - 150.0f) < 4.0f,
               "身体偏好必须保持身体比例瞄点");
    }
    {
        Aim aim(config);
        const auto result = aim.process(
            make(1, AimFrame::PreferredPart::HEAD, false, true));
        expect(result.status == AimStatus::SUCCESS && result.has_target &&
                   std::fabs(result.target.base_aim_y - 90.0f) < 4.0f,
               "只有单个头框时也必须瞄头并产生目标");
    }
    {
        Aim aim(config);
        const auto result = aim.process(
            make(1, AimFrame::PreferredPart::BODY, true, false));
        expect(result.status == AimStatus::SUCCESS && result.has_target &&
                   std::fabs(result.target.base_aim_y - 150.0f) < 4.0f,
               "只有单个身体框时也必须产生身体瞄点");
    }
    {
        // BODY 模式下即使配置的 body_aim_height_ratio 偏高（如 0.16）或目标蹲姿/半遮挡，
        // 关联到头框时瞄点也必须避开头框下缘，不再落入头部。
        AimConfig tight = config;
        tight.body_aim_height_ratio = 0.16f;
        AimFrame crouched = make_frame(1, base);
        crouched.preferred_part = AimFrame::PreferredPart::BODY;
        crouched.detections = {
            Detection{120.0f, 120.0f, 180.0f, 180.0f, 0.90f, 0}, // body h=60 (120..180)
            Detection{142.0f, 120.0f, 158.0f, 136.0f, 0.88f, 1}, // head y=120..136 (head_bot=0.267)
        };
        Aim aim_body(tight);
        const auto body_result = aim_body.process(crouched);
        expect(body_result.status == AimStatus::SUCCESS && body_result.has_target &&
                   body_result.target.base_aim_y > 136.0f &&
                   body_result.target.base_aim_y <= 120.0f + 60.0f * 0.42f + 1.0f,
               "BODY 模式下身体瞄点必须落在关联头框下缘以下且不超过胸上部上限");

        crouched.preferred_part = AimFrame::PreferredPart::HEAD;
        Aim aim_head(tight);
        const auto head_result = aim_head.process(crouched);
        expect(head_result.status == AimStatus::SUCCESS && head_result.has_target &&
                   std::fabs(head_result.target.base_aim_y - 128.0f) < 3.0f,
               "HEAD 模式（如手枪）仍必须直接瞄准头框中心");
    }
}

void test_phase3_compressed_establishment_dual_track_and_vertical_prediction() {
    // 1. 验证默认 55ms 建立期在 90ms 内快速激活，且 32ms 时域上限不再被 16ms 硬截断，
    //    以及光流短暂 FOREGROUND 遮挡期间由双轨世界速度接力保持有界提前。
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 0.0f;
    config.smoothing = 1.0f;
    config.counts_per_pixel_x = 0.5f;
    config.counts_per_pixel_y = 0.5f;
    config.plant_source_pixels_per_count_x = 0.0f; // 自动推导 1 / counts_per_pixel_x = 2.0
    config.max_counts_per_frame = 50.0f;
    config.acquisition_range_percent = 120.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 30.0f;
    config.max_delay_compensation_ms = 40.0f;
    config.max_delay_compensation_percent = 30.0f;
    config.enable_prediction = true;
    config.enable_vertical_prediction = true;
    config.enable_dual_track_world_velocity = true;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    int first_lead_frame = -1;
    bool maintained_during_fg_gap = false;
    bool saw_vertical_lead = false;
    bool vertical_zeroed_on_recoil = false;
    for (int i = 0; i < 40; ++i) {
        AimFrame f;
        f.sequence = static_cast<std::uint64_t>(i + 1);
        f.captured_at = base + std::chrono::milliseconds(i * 10);
        f.control_at = f.captured_at + std::chrono::milliseconds(2);
        f.roi_width = f.roi_height = 320;
        f.control_center_x = 160.0f;
        f.control_center_y = 160.0f;
        f.lock_active = true;
        f.observation_epoch = 1;
        f.recoil_y_owned = (i >= 32);
        const float cx = 160.0f + i * 2.5f;
        const float cy = 160.0f + i * 1.8f;
        f.detections = {{cx - 20.0f, cy - 40.0f, cx + 20.0f, cy + 40.0f, 0.95f, 0}};
        if (i > 0) {
            const bool fg_gap = (i >= 18 && i <= 23);
            f.background_motion_x = {
                fg_gap ? AimBackgroundMotionStatus::FOREGROUND : AimBackgroundMotionStatus::VALID,
                static_cast<std::uint64_t>(i), f.sequence,
                f.captured_at - std::chrono::milliseconds(10), f.captured_at,
                1, 0.0f, 0.9f, 0.0f, fg_gap ? 0 : 8};
        }
        const auto r = aim.process(f);
        expect(r.status == AimStatus::SUCCESS && r.has_target, "Phase3 预测验证帧须处理成功");
        if (first_lead_frame < 0 && r.target.lead_active && r.target.lead_x > 0.25f) {
            first_lead_frame = i;
        }
        if (i == 22 && r.target.lead_active && r.target.lead_x > 0.25f) {
            maintained_during_fg_gap = true;
        }
        if (i >= 12 && i < 32 && r.target.lead_active && r.target.lead_y > 0.10f) {
            saw_vertical_lead = true;
        }
        if (i >= 35 && std::fabs(r.target.lead_y) <= 0.001f) {
            vertical_zeroed_on_recoil = true;
        }
    }
    expect(first_lead_frame >= 0 && first_lead_frame <= 9,
           "Phase3 压缩建立期后必须在 90ms 内建立 X 预测，首帧=" + std::to_string(first_lead_frame));
    expect(maintained_during_fg_gap,
           "Phase3 光流短暂 FOREGROUND 遮挡期间双轨世界速度必须保持有界 X 提前");
    expect(saw_vertical_lead && vertical_zeroed_on_recoil,
           "Phase3 开放 Y 轴有界预测且压枪接管 Y 后必须立即冻结归零");
}

void test_preview_unlock_takeover_clears_negative_residual_and_avoids_startup_lag() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.65f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.400f;
    config.max_counts_per_frame = 14.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 22.0f;
    config.max_delay_compensation_ms = 50.0f;
    config.target_transition_ms = 20.0f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    int first8_sum = 0;
    float takeover_residual = 999.0f;
    for (int i = 0; i < 36; ++i) {
        AimFrame f;
        f.sequence = static_cast<std::uint64_t>(i + 1);
        f.observation_epoch = 1;
        f.captured_at = base + std::chrono::nanoseconds(static_cast<long long>(i) * 4166667LL);
        f.control_at = f.captured_at + std::chrono::milliseconds(6);
        f.roi_width = f.roi_height = 320;
        f.control_center_x = f.control_center_y = 160.0f;
        f.lock_active = (i >= 20);
        f.ease_first_activation = true;
        f.detections = {{224.0f, 136.0f, 256.0f, 216.0f, 0.95f, 0}};
        if (i > 0) {
            f.background_motion_x = {AimBackgroundMotionStatus::VALID,
                static_cast<std::uint64_t>(i), f.sequence,
                base + std::chrono::nanoseconds(static_cast<long long>(i - 1) * 4166667LL),
                f.captured_at, 1, 0.0f, 0.95f, 0.0f, 2};
        }
        const auto r = aim.process(f);
        expect(r.status == AimStatus::SUCCESS && r.has_target, "预览接管回归必须保留目标");
        if (r.has_command && f.lock_active) {
            aim.record_backend_completed_command(f.sequence, f.control_at,
                r.command.dx_counts, r.command.dy_counts);
        }
        if (i == 20) takeover_residual = r.control.feedforward_x_counts;
        if (i >= 20 && i < 28) first8_sum += std::abs(r.command.dx_counts);
    }
    expect(std::fabs(takeover_residual) <= 0.001f && first8_sum >= 25,
           "松键大误差预览后接管必须清零残差并迅速起手，residual=" +
               std::to_string(takeover_residual) + "，first8_sum=" + std::to_string(first8_sum));
}

void test_prediction_bridges_intermittent_edge_jitter_dips() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.65f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.400f;
    config.max_counts_per_frame = 14.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 22.0f;
    config.max_delay_compensation_ms = 50.0f;
    config.max_delay_compensation_percent = 30.0f;
    config.enable_prediction = true;
    config.max_prediction_lead_percent = 40.0f;
    config.prediction_establishment_ms = 30.0f;
    config.max_prediction_horizon_ms = 50.0f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    int eval_frames = 0, active_frames = 0;
    float lead_at_120ms = 0.0f;
    for (int i = 0; i < 120; ++i) {
        AimFrame f;
        f.sequence = static_cast<std::uint64_t>(i + 1);
        f.observation_epoch = 1;
        f.captured_at = base + std::chrono::nanoseconds(static_cast<long long>(i) * 4166667LL);
        f.control_at = f.captured_at + std::chrono::milliseconds(6);
        f.roi_width = f.roi_height = 320;
        f.control_center_x = f.control_center_y = 160.0f;
        f.lock_active = true;
        // 240 px/s (1.0 px/frame)，每 5 帧出现 1 帧单边微抖导致单帧 common_edge_motion=0
        const float cx = 140.0f + 1.0f * i;
        const float half_w = 16.0f + ((i % 5 == 4) ? -1.1f : 0.0f);
        f.detections = {{cx - half_w, 122.0f, cx + half_w, 198.0f, 0.95f, 0}};
        if (i > 0) {
            f.background_motion_x = {AimBackgroundMotionStatus::VALID,
                static_cast<std::uint64_t>(i), f.sequence,
                base + std::chrono::nanoseconds(static_cast<long long>(i - 1) * 4166667LL),
                f.captured_at, 1, 0.0f, 0.95f, 0.0f, 2};
        }
        const auto r = aim.process(f);
        expect(r.status == AimStatus::SUCCESS && r.has_target, "边界抖动桥接回归必须保留目标");
        if (i >= 24) {
            ++eval_frames;
            if (r.target.lead_active && r.target.lead_x > 1.0f) ++active_frames;
        }
        if (i == 29) lead_at_120ms = r.target.lead_x;
    }
    expect(active_frames * 10 >= eval_frames * 9 && lead_at_120ms >= 7.0f,
           "间歇单帧边界抖动下预测不得掉线且 120ms 内须充分建立，active=" +
               std::to_string(active_frames) + "/" + std::to_string(eval_frames) +
               "，lead@120ms=" + std::to_string(lead_at_120ms));
}

void test_calibrated_vertical_plant_prevents_large_diagonal_overshoot_and_starvation() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.body_aim_height_ratio = 0.30f;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.65f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.400f;
    config.plant_source_pixels_per_count_y = 0.5215f;
    config.max_counts_per_frame = 14.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 22.0f;
    config.max_delay_compensation_ms = 50.0f;
    config.target_transition_ms = 20.0f;
    Aim aim(config);
    constexpr double plant = 0.5215;
    constexpr double obs_age = 0.0065;
    constexpr double delay_s = 0.022;
    double cam_x = 0.0, cam_y = 0.0, prev_cam_x = 0.0;
    struct Pending { double t; int dx; int dy; };
    std::vector<Pending> cmds;
    std::size_t applied = 0;
    const auto base = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    int first8_dx = 0;
    double overshoot_y = 0.0;
    for (int i = 0; i < 80; ++i) {
        const long long t_ns = static_cast<long long>(i) * 4166667LL;
        const double t = t_ns * 1e-9;
        while (applied < cmds.size() && cmds[applied].t <= t) {
            cam_x += cmds[applied].dx * plant;
            cam_y += cmds[applied].dy * plant;
            ++applied;
        }
        const float cx = 160.0f + 80.0f - static_cast<float>(cam_x);
        const float cy = 160.0f + 30.0f - static_cast<float>(cam_y);
        const bool locked = i >= 10;
        AimFrame f;
        f.sequence = static_cast<std::uint64_t>(i + 1);
        f.observation_epoch = 1;
        f.captured_at = base + std::chrono::nanoseconds(t_ns);
        f.control_at = f.captured_at + std::chrono::nanoseconds(static_cast<long long>(obs_age * 1e9));
        f.roi_width = f.roi_height = 320;
        f.control_center_x = f.control_center_y = 160.0f;
        f.lock_active = locked;
        f.ease_first_activation = true;
        f.detections = {{cx - 16.0f, cy - 24.0f, cx + 16.0f, cy + 56.0f, 0.95f, 0}};
        if (i > 0) {
            f.background_motion_x = {AimBackgroundMotionStatus::VALID,
                static_cast<std::uint64_t>(i), f.sequence,
                base + std::chrono::nanoseconds(static_cast<long long>(i - 1) * 4166667LL),
                f.captured_at, 1, static_cast<float>(-(cam_x - prev_cam_x)), 1.0f, 0.0f, 2};
        }
        prev_cam_x = cam_x;
        const auto r = aim.process(f);
        expect(r.status == AimStatus::SUCCESS && r.has_target, "标定Y闭环回归必须保留目标");
        if (r.has_command && locked) {
            aim.record_backend_completed_command(f.sequence, f.control_at,
                r.command.dx_counts, r.command.dy_counts);
            cmds.push_back({t + obs_age + delay_s, r.command.dx_counts, r.command.dy_counts});
        }
        if (locked) {
            const int k = i - 10;
            if (k < 8) first8_dx += std::abs(r.command.dx_counts);
            if (cy - 160.0f < 0.0f) overshoot_y = std::max(overshoot_y, static_cast<double>(160.0f - cy));
        }
    }
    expect(overshoot_y <= 2.0 && first8_dx >= 50,
           "启用标定Y闭环后大斜向Y过冲须<=2px且前8帧X起手>=50，ov_y=" +
               std::to_string(overshoot_y) + "，first8_dx=" + std::to_string(first8_dx));
}

void test_prediction_single_frame_inconsistent_bg_preserves_moving_residual() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.65f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.400f;
    config.max_counts_per_frame = 14.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 22.0f;
    config.max_delay_compensation_ms = 50.0f;
    config.max_delay_compensation_percent = 30.0f;
    config.enable_prediction = true;
    config.max_prediction_lead_percent = 40.0f;
    config.prediction_establishment_ms = 30.0f;
    config.max_prediction_horizon_ms = 50.0f;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    bool checked_gap = false;
    bool preserved_lead = false;
    int gap_dx = 0;
    for (int i = 0; i < 60; ++i) {
        AimFrame f;
        f.sequence = static_cast<std::uint64_t>(i + 1);
        f.observation_epoch = 1;
        f.captured_at = base + std::chrono::nanoseconds(static_cast<long long>(i) * 4166667LL);
        f.control_at = f.captured_at + std::chrono::milliseconds(6);
        f.roi_width = f.roi_height = 320;
        f.control_center_x = f.control_center_y = 160.0f;
        f.lock_active = true;
        const float cx = 145.0f + 1.2f * i;
        f.detections = {{cx - 18.0f, 122.0f, cx + 18.0f, 198.0f, 0.95f, 0}};
        if (i > 0) {
            const bool is_gap = (i == 40);
            f.background_motion_x = {
                is_gap ? AimBackgroundMotionStatus::INCONSISTENT : AimBackgroundMotionStatus::VALID,
                static_cast<std::uint64_t>(i), f.sequence,
                base + std::chrono::nanoseconds(static_cast<long long>(i - 1) * 4166667LL),
                f.captured_at, 1, 0.0f, 0.95f, 0.0f, is_gap ? 0 : 2};
        }
        const auto r = aim.process(f);
        expect(r.status == AimStatus::SUCCESS && r.has_target, "单帧INCONSISTENT回归必须保留目标");
        if (r.has_command) {
            aim.record_backend_completed_command(f.sequence, f.control_at,
                r.command.dx_counts, r.command.dy_counts);
        }
        if (i == 40) {
            checked_gap = true;
            preserved_lead = r.target.lead_active && r.target.lead_x > 1.0f;
            gap_dx = r.command.dx_counts;
        }
    }
    expect(checked_gap && preserved_lead && gap_dx >= 0,
           "移动靶预测激活期间单帧INCONSISTENT不得掉线或反向反抽，preserved=" +
               std::to_string(preserved_lead) + "，gap_dx=" + std::to_string(gap_dx));
}

void test_opposite_strafe_single_frame_inconsistent_bg_avoids_reverse_kick() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.deadzone_pixels = 1.5f;
    config.smoothing = 0.65f;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.400f;
    config.plant_source_pixels_per_count_y = 0.5215f;
    config.max_counts_per_frame = 14.0f;
    config.enable_delay_compensation = true;
    config.control_delay_ms = 22.0f;
    config.max_delay_compensation_ms = 50.0f;
    config.max_delay_compensation_percent = 30.0f;
    config.enable_prediction = false;
    Aim aim(config);
    const auto base = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    int gap_dx = 0;
    int recover_dx = 0;
    bool checked_gap = false;
    // 模拟人物与目标反向移动：目标向左高速移动（屏幕微过零前持续发负向命令），第 35 帧单帧 INCONSISTENT 且误差微正 (+2.5px)
    for (int i = 0; i < 45; ++i) {
        AimFrame f;
        f.sequence = static_cast<std::uint64_t>(i + 1);
        f.observation_epoch = 1;
        f.captured_at = base + std::chrono::nanoseconds(static_cast<long long>(i) * 4166667LL);
        f.control_at = f.captured_at + std::chrono::milliseconds(4);
        f.roi_width = f.roi_height = 320;
        f.control_center_x = f.control_center_y = 160.0f;
        f.lock_active = true;
        const float cx = (i < 34) ? (148.0f + 0.35f * static_cast<float>(i)) : (162.5f);
        f.detections = {{cx - 18.0f, 122.0f, cx + 18.0f, 198.0f, 0.95f, 0}};
        if (i > 0) {
            const bool is_gap = (i == 35);
            f.background_motion_x = {
                is_gap ? AimBackgroundMotionStatus::INCONSISTENT : AimBackgroundMotionStatus::VALID,
                static_cast<std::uint64_t>(i), f.sequence,
                base + std::chrono::nanoseconds(static_cast<long long>(i - 1) * 4166667LL),
                f.captured_at, 1, is_gap ? 0.0f : 5.0f, 0.95f, 0.0f, is_gap ? 0 : 4};
        }
        const auto r = aim.process(f);
        expect(r.status == AimStatus::SUCCESS && r.has_target, "反向移动单帧INCONSISTENT回归必须保留目标");
        if (r.has_command) {
            aim.record_backend_completed_command(f.sequence, f.control_at,
                r.command.dx_counts, r.command.dy_counts);
        }
        if (i == 35) {
            checked_gap = true;
            gap_dx = r.command.dx_counts;
        } else if (i == 36) {
            recover_dx = r.command.dx_counts;
        }
    }
    expect(checked_gap && gap_dx <= 0 && recover_dx <= -2,
           "反向高速移动追踪遇单帧INCONSISTENT不得反向抽搐且恢复帧不得反向灌毒锁死，gap_dx=" +
               std::to_string(gap_dx) + "，recover_dx=" + std::to_string(recover_dx));
}

void test_corpse_collapse_releases_lock_without_affecting_crouch() {
    AimConfig config;
    config.min_confirmed_hits = 2;
    config.max_lost_frames = 4;
    config.acquisition_range_percent = 100.0f;
    config.enable_prediction = false;
    config.enable_delay_compensation = false;
    Aim aim(config);
    const auto t0 = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    std::uint64_t seq = 1;
    const auto step = [&](float cx, float cy, float w, float h, float conf = 0.90f) {
        AimFrame frame = make_frame(seq, t0 + std::chrono::milliseconds(static_cast<int>(seq * 4)));
        frame.control_at = frame.captured_at + std::chrono::milliseconds(1);
        frame.lock_active = true;
        Detection det;
        det.class_id = 0;
        det.confidence = conf;
        det.x1 = cx - w * 0.5f;
        det.y1 = cy - h * 0.5f;
        det.x2 = cx + w * 0.5f;
        det.y2 = cy + h * 0.5f;
        frame.detections = {det};
        ++seq;
        return aim.process(frame);
    };

    // 1. 站立活人稳定锁定
    AimResult standing;
    for (int i = 0; i < 5; ++i) standing = step(165.0f, 180.0f, 40.0f, 100.0f);
    expect(standing.has_target, "站立活人目标应正常锁定");

    // 2. 蹲姿（高度 76%，宽高比 0.53）保持锁定，不得误判倒地
    AimResult crouched;
    for (int i = 0; i < 5; ++i) crouched = step(165.0f, 192.0f, 40.0f, 76.0f);
    expect(crouched.has_target, "蹲姿活人（高度约 75%）不得被倒地塌缩抑制误解除锁定");

    // 3. 中弹倒地持续塌缩（连续多帧单调缩水 88 -> 78 -> 68 -> 58）后立刻解除锁定
    (void)step(165.0f, 186.0f, 40.0f, 88.0f, 0.85f);
    (void)step(165.0f, 192.0f, 40.0f, 78.0f, 0.80f);
    (void)step(165.0f, 198.0f, 40.0f, 68.0f, 0.72f);
    const AimResult collapsed = step(165.0f, 204.0f, 40.0f, 58.0f, 0.65f);
    expect(!collapsed.has_target, "倒地尸体连续单调高度塌缩后必须立刻释放目标锁定");

    // 4. 原地短期内冒出的扁平/低置信度尸体残影新 Track 不得被重锁
    for (int i = 0; i < 6; ++i) {
        AimFrame empty = make_frame(seq, t0 + std::chrono::milliseconds(static_cast<int>(seq * 4)));
        empty.control_at = empty.captured_at + std::chrono::milliseconds(1);
        empty.lock_active = true;
        ++seq;
        (void)aim.process(empty);
    }
    AimResult corpse_respawn;
    for (int i = 0; i < 3; ++i) corpse_respawn = step(168.0f, 204.0f, 44.0f, 54.0f, 0.52f);
    expect(!corpse_respawn.has_target, "倒地抑制期内原地扁平低置信度尸体残影不得被重新锁定");

    // 5. 紧接着视角转向健康站立的新目标（高度 88px、置信度 0.94）必须立刻恢复锁定，不得被旧倒地轨迹粘住失效
    AimResult second_target;
    for (int i = 0; i < 4; ++i) second_target = step(175.0f, 170.0f, 36.0f, 88.0f, 0.94f);
    expect(second_target.has_target, "目标 1 倒地后转向健康站立的目标 2 必须立刻重新锁定");
}

void test_corpse_fast_flat_and_low_head_only_collapse() {
    AimConfig config;
    config.min_confirmed_hits = 2;
    config.max_lost_frames = 4;
    config.acquisition_range_percent = 100.0f;
    config.enable_prediction = false;
    config.enable_delay_compensation = false;

    // 1) 快速瞬躺扁平尸体（1-2 帧内直接由站立窄框坍缩为横躺宽扁框 aspect >= 1.05, height_ratio <= 0.60）必须立刻断锁
    {
        Aim aim(config);
        const auto t0 = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        std::uint64_t seq = 1;
        const auto step_body = [&](float cx, float cy, float w, float h) {
            AimFrame frame = make_frame(seq, t0 + std::chrono::milliseconds(static_cast<int>(seq * 4)));
            frame.control_at = frame.captured_at + std::chrono::milliseconds(1);
            frame.lock_active = true;
            frame.detections = {Detection{cx - w * 0.5f, cy - h * 0.5f, cx + w * 0.5f, cy + h * 0.5f, 0.88f, 0}};
            ++seq;
            return aim.process(frame);
        };
        AimResult stand_r;
        for (int i = 0; i < 4; ++i) stand_r = step_body(165.0f, 175.0f, 38.0f, 100.0f);
        expect(stand_r.has_target, "站立目标应正常锁定");
        const AimResult flat = step_body(165.0f, 208.0f, 82.0f, 46.0f);
        expect(!flat.has_target, "快速瞬躺宽扁尸体框必须立即断锁");
    }

    // 2) 身体框消失后退化为坠落至原下半截地面的孤立 head_only 死人头：必须立即断锁
    {
        Aim aim(config);
        const auto t0 = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        std::uint64_t seq = 1;
        AimResult stand_r;
        for (int i = 0; i < 4; ++i) {
            AimFrame frame = make_frame(seq, t0 + std::chrono::milliseconds(static_cast<int>(seq * 4)));
            frame.control_at = frame.captured_at + std::chrono::milliseconds(1);
            frame.lock_active = true;
            frame.detections = {Detection{145.0f, 120.0f, 185.0f, 220.0f, 0.90f, 0}};
            ++seq;
            stand_r = aim.process(frame);
        }
        expect(stand_r.has_target, "全身站立阶段应保持锁定");
        AimFrame head_drop = make_frame(seq, t0 + std::chrono::milliseconds(static_cast<int>(seq * 4)));
        head_drop.control_at = head_drop.captured_at + std::chrono::milliseconds(1);
        head_drop.lock_active = true;
        head_drop.detections = {Detection{158.0f, 196.0f, 176.0f, 214.0f, 0.85f, 1}};
        expect(!aim.process(head_drop).has_target, "坠落至原身体下半截的孤立 head_only 死人头必须立即断锁");
    }
}

void test_kneeling_corpse_world_drop_and_height_memory_zone() {
    AimConfig config;
    config.min_confirmed_hits = 2;
    config.max_lost_frames = 4;
    config.acquisition_range_percent = 100.0f;
    config.enable_prediction = false;
    config.enable_delay_compensation = false;
    Aim aim(config);
    const auto t0 = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    std::uint64_t seq = 1;
    const auto step_box = [&](float x1, float y1, float x2, float y2, float conf = 0.88f) {
        AimFrame frame = make_frame(seq, t0 + std::chrono::milliseconds(static_cast<int>(seq * 4)));
        frame.control_at = frame.captured_at + std::chrono::milliseconds(1);
        frame.lock_active = true;
        frame.detections = {Detection{x1, y1, x2, y2, conf, 0}};
        ++seq;
        return aim.process(frame);
    };

    // 1. 站立目标稳定锁定：身高 100px (y1=125..y2=225, aim_y=160)，aspect=0.36
    AimResult standing;
    for (int i = 0; i < 4; ++i) standing = step_box(148.0f, 125.0f, 184.0f, 225.0f, 0.92f);
    expect(standing.has_target, "跪姿倒地测试：站立阶段必须正常锁定");

    // 2. 正面跪倒/蜷缩：宽高比仍为窄框 (<0.62) 且置信度仍高达 0.88 (>=0.65)，
    //    连续缩水伴随世界系头顶持续下坠（y1 125->136->145->153, h 100->89->80->72）应提前断锁，无需等到 0.62。
    (void)step_box(148.0f, 136.0f, 184.0f, 225.0f, 0.88f);
    (void)step_box(148.0f, 145.0f, 184.0f, 225.0f, 0.88f);
    const AimResult kneeling_collapsed = step_box(148.0f, 153.0f, 184.0f, 225.0f, 0.88f);
    expect(!kneeling_collapsed.has_target,
           "正面跪姿倒地即使 aspect<0.62 且 conf>=0.65，头顶下坠+连续缩水至 <=76% 也必须立即断锁");

    // 3. 紧接着下一帧在同一跪倒位置冒出高置信度窄框死尸（h=72, y1=153, aspect=0.50, conf=0.88）：
    //    collapsed_zones 身高记忆必须拦截接力新建 Track，防止 trk 接力下拽。
    for (int i = 0; i < 3; ++i) {
        const AimResult relay = step_box(148.0f, 153.0f, 184.0f, 225.0f, 0.88f);
        expect(!relay.has_target,
               "倒地禁区身高记忆必须阻断高置信窄框跪倒死尸新建 Track 接力锁尸");
    }

    // 4. 同区域走入满身高站立新活人（h=96 >= 0.84*100, y1=127）：必须立即放行锁定。
    AimResult fresh_standing;
    for (int i = 0; i < 3; ++i) {
        fresh_standing = step_box(149.0f, 127.0f, 185.0f, 223.0f, 0.94f);
    }
    expect(fresh_standing.has_target,
           "倒地禁区内满身高站立新活人必须零延迟恢复锁定");
}

void test_recoil_mixed_aim_damps_jitter_and_caps_spray_transfer() {
    AimConfig config;
    config.min_confirmed_hits = 1;
    config.counts_per_pixel_x = 0.425f;
    config.counts_per_pixel_y = 0.400f;
    config.smoothing = 0.45f;
    config.max_counts_per_frame = 9.0f;
    config.deadzone_pixels = 1.5f;
    config.acquisition_range_percent = 100.0f;
    config.enable_prediction = false;
    config.enable_delay_compensation = false;
    Aim aim(config);
    const auto t0 = std::chrono::steady_clock::now() + std::chrono::seconds(1);

    // 1. 压枪期间枪口微抖（目标偏离中心 3.5px <= 4.5px 防抖死区）：Aim 必须静默零输出，不与压枪对抗。
    AimFrame jitter_frame = make_frame(1, t0);
    jitter_frame.control_at = t0 + std::chrono::milliseconds(1);
    jitter_frame.lock_active = true;
    jitter_frame.recoil_y_owned = true;
    jitter_frame.detections = {body_box(163.5f, 160.0f, 40.0f, 100.0f)};
    const AimResult quiet = aim.process(jitter_frame);
    expect(quiet.has_target && quiet.command.dx_counts == 0 && quiet.command.dy_counts == 0,
           "压枪期间枪口微抖在防抖死区内不得触发 Aim 水平对抗输出");

    // 2. 扫射转移至右侧新目标（x=230，偏离 +70px）：Aim 应以温和限幅（<=3 counts/帧）平滑跟进。
    AimFrame transfer_frame = make_frame(2, t0 + std::chrono::milliseconds(4));
    transfer_frame.control_at = transfer_frame.captured_at + std::chrono::milliseconds(1);
    transfer_frame.lock_active = true;
    transfer_frame.recoil_y_owned = true;
    transfer_frame.detections = {body_box(230.0f, 160.0f, 40.0f, 100.0f)};
    const AimResult transfer = aim.process(transfer_frame);
    expect(transfer.has_target && transfer.command.dx_counts > 0 &&
               transfer.command.dx_counts <= 3 && transfer.command.dy_counts == 0,
           "压枪扫射转移时 Aim 应柔和同向输出且单帧不超过 3 counts 防晃动");
}

void test_strafe_parallax_viewpunch_and_nested_head_steal_micro_jitter() {
    // 1. 嵌套半身残影框防抢头 + HEAD 模式下 1~3 帧头框闪烁防垂直抽动
    {
        AimConfig cfg;
        cfg.min_confirmed_hits = 1;
        cfg.person_class_ids = {2};
        cfg.head_class_ids = {3};
        cfg.body_aim_height_ratio = 0.28f;
        cfg.deadzone_pixels = 1.5f;
        Aim aim(cfg);
        const auto t0 = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        for (int i = 0; i < 6; ++i) {
            AimFrame f = make_frame(static_cast<std::uint64_t>(i + 1), t0 + std::chrono::milliseconds(i * 4));
            f.control_at = f.captured_at + std::chrono::milliseconds(1);
            f.lock_active = true;
            f.preferred_part = AimFrame::PreferredPart::HEAD;
            f.detections.push_back(Detection{121.0f, 142.0f, 224.0f, 320.0f, 0.90f, 2});
            if (i == 2) {
                // 嵌套上半身残影框（IoU=0.34 < 0.45 未被标准 NMS 压制，但 IoSmaller=0.97）不得抢走头框
                f.detections.push_back(Detection{124.0f, 140.0f, 221.0f, 207.0f, 0.55f, 2});
            }
            if (i != 4) {
                // 第 5 帧模拟单帧头框漏检，HEAD 模式下瞄点不得向胸口(191.8)大幅下跳
                f.detections.push_back(Detection{166.0f, 139.0f, 192.0f, 177.0f, 0.75f, 3});
            }
            const AimResult r = aim.process(f);
            expect(r.has_target && std::fabs(r.target.base_aim_y - 158.0f) < 3.5f,
                   "嵌套半身残影框与单帧丢头不得把 HEAD 瞄点拽向胸口引发垂直微抖，i=" +
                       std::to_string(i) + " base_y=" + std::to_string(r.target.base_aim_y));
        }
    }

    // 2. 大后坐力单点（如 Deagle viewpunch 28px）触发单帧光流 INCONSISTENT 时，不得把世界速度灌毒至数千 counts/s
    {
        AimConfig cfg;
        cfg.min_confirmed_hits = 1;
        cfg.person_class_ids = {2};
        cfg.head_class_ids = {3};
        cfg.deadzone_pixels = 1.5f;
        cfg.smoothing = 0.439f;
        cfg.counts_per_pixel_x = 0.425f;
        cfg.counts_per_pixel_y = 0.400f;
        cfg.max_counts_per_frame = 9.0f;
        cfg.output_slew_counts_per_second = 704.3f;
        cfg.enable_delay_compensation = true;
        cfg.control_delay_ms = 22.0f;
        cfg.max_delay_compensation_ms = 50.0f;
        Aim aim(cfg);
        const auto t0 = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        for (int i = 0; i < 12; ++i) {
            AimFrame f = make_frame(static_cast<std::uint64_t>(i + 1),
                                    t0 + std::chrono::nanoseconds(static_cast<long long>(i) * 4166667LL));
            f.observation_epoch = 1;
            f.control_at = f.captured_at + std::chrono::milliseconds(2);
            f.lock_active = true;
            const float kick = (i >= 8) ? 28.0f : 0.0f;
            f.detections = {Detection{132.0f + kick, 130.0f + kick * 0.5f, 172.0f + kick, 230.0f + kick * 0.5f, 0.92f, 2}};
            if (i > 0) {
                const bool kick_frame = (i == 8);
                f.background_motion_x = {
                    kick_frame ? AimBackgroundMotionStatus::INCONSISTENT : AimBackgroundMotionStatus::VALID,
                    static_cast<std::uint64_t>(i), f.sequence,
                    t0 + std::chrono::nanoseconds(static_cast<long long>(i - 1) * 4166667LL),
                    f.captured_at, 1, 0.0f, kick_frame ? 0.0f : 0.92f, 0.0f, kick_frame ? 0 : 6};
            }
            const AimResult r = aim.process(f);
            if (r.has_command) {
                aim.record_backend_completed_command(f.sequence, f.control_at, r.command.dx_counts, r.command.dy_counts);
            }
            if (i >= 8) {
                expect(std::fabs(r.control.observer_target_velocity_x_counts_per_second) < 200.0f &&
                           std::fabs(r.control.execution_world_preview_x_counts) < 5.0,
                       "Deagle开火viewpunch导致单帧光流失效时不得产生数千counts/s虚假世界速度尖峰");
            }
        }
    }
}

int main() {
    test_strafe_parallax_viewpunch_and_nested_head_steal_micro_jitter();
    test_weapon_class_head_preference();
    test_delayed_tracking_original_half_gain_conservation();
    test_status_transition_logs_are_limited();

    LogConfig log_config;
    log_config.enable_console = false;
    log_config.enable_file = false;
    log_config.enable_ringbuf = false;
    Log::init(log_config);

    test_current_same_center_edge_perturbation_preserves_x_maintenance();
    test_current_nearcenter_position_tail_preserves_maintenance();
    test_position_tail_lifecycle_matches_fresh_tracking();
    test_invalid_input();
    test_frame_order_contract();
    test_head_body_merge_and_confirmation();
    test_selected_target_exposes_only_current_matched_observation();
    test_head_only_uses_parameterized_aim_region();
    test_short_loss_keeps_track_id();
    test_command_limit_and_reset();
    test_output_slew_limits_command_growth_in_time_domain();
    test_tracking_deadzone_keeps_x_independent_of_y_error();
    test_tracking_vector_limit_preserves_y_when_x_saturates();
    test_tracking_vector_limit_respects_continuous_and_integer_boundary();
    test_source_pixel_scale_controls_mouse_counts();
    test_global_head_body_assignment();
    test_head_body_normalized_aim_stays_stable();
    test_body_shape_jitter_keeps_base_on_current_track_anchor();
    test_body_shape_jitter_preserves_horizontal_velocity();
    test_coherent_center_jitter_keeps_base_on_current_track_anchor();
    test_coherent_center_jitter_preserves_horizontal_velocity();
    test_multiframe_pose_keeps_base_on_current_track_anchor();
    test_sparse_pose_keeps_base_on_current_track_anchor();
    test_horizontal_reference_velocity_is_speed_independent();
    test_horizontal_reference_velocity_uses_capture_time_across_gaps();
    test_current_base_tracks_reversal_without_boundary_inventory();
    test_horizontal_unsupported_prediction_does_not_stick_at_range_boundary();
    test_horizontal_confirmed_release_does_not_snap_hidden_inventory();
    test_horizontal_persistent_innovation_keeps_velocity_and_delay_continuous();
    test_horizontal_maneuver_accepts_coherent_second_reversal();
    test_horizontal_maneuver_outliers_preserve_velocity();
    test_current_horizontal_observation_updates_position_during_maneuver();
    test_horizontal_pose_trend_recovers_after_body_semantic_loss();
    test_sparse_center_outliers_preserve_velocity_and_current_base();
    test_horizontal_partial_visibility_isolates_small_transients();
    test_partial_visibility_exact_three_recovers_track_width();
    test_horizontal_partial_rebuild_does_not_inject_velocity();
    test_head_only_width_change_skips_body_partial_guard();
    test_partial_visibility_persistent_geometry_recovers_track_width();
    test_current_x_response_inside_deadzone();
    test_current_opposed_edges_preserve_x_motion_request();
    test_opposed_width_stop_and_release();
    test_partial_body_reference_obeys_current_visible_window();
    test_partial_body_reference_does_not_replace_other_geometry();
    test_partial_body_reference_clears_after_gap_and_reset();
    test_vertical_jump_pose_protection_keeps_configured_aim_height();
    test_body_aim_range_is_static_safe_and_motion_bounded();
    test_multi_target_crossing_keeps_selected_identity();
    test_tentative_duplicate_cannot_steal_confirmed_observation();
    test_confirmed_duplicate_cannot_starve_selected_observation();
    test_selected_association_bias_does_not_hijack_distinct_target();
    test_loss_prediction_does_not_compound_time();
    test_observation_age_adds_bounded_lead();
    test_prediction_lead_can_leave_box_with_bounded_distance();
    test_close_observed_boxes_intersect_control_range();
    test_dynamic_control_range_does_not_reduce_observation();
    test_prediction_hysteresis_avoids_crosshair_oscillation();
    test_delayed_prediction_reentry_uses_elapsed_time();
    test_no_delay_prediction_reentry_uses_submillisecond_capture_time();
    test_no_delay_prediction_rearm_uses_elapsed_time();
    test_no_delay_prediction_reentry_uses_elapsed_time();
    test_no_delay_prediction_precomputes_while_unlocked();
    test_prediction_reentry_requires_one_continuous_direction();
    test_delayed_prediction_reentry_keeps_one_axis_witness();
    test_delayed_prediction_candidate_clears_on_predicted_loss();
    test_delayed_prediction_candidate_clears_on_identity_switch();
    test_delayed_prediction_candidate_reset_matches_fresh_instance();
    test_closed_loop_view_feedback_converges_without_limit_cycle();
    test_control_trajectory_never_moves_away_from_target();
    test_integral_tracks_constant_velocity_with_bounded_error();
    test_delayed_closed_loop_holds_moving_base_point();
    test_delayed_closed_loop_holds_moving_base_point(true);
    test_current_deadzone_crossing_preserves_x_maintenance_state();
    failures += run_aim_feedback_budget_tests();
    failures += run_aim_width_observation_tests();
    test_deadzone_state_settles_with_noise_and_release();
    test_delayed_pose_closed_loop_keeps_tracking_pi_continuous();
    test_vertical_shape_noise_does_not_stutter_horizontal_tracking();
    test_backend_completed_command_feedback_contract();
    test_backend_completed_delay_inventory_changes_tracking_reversal_response();
    test_faster_closing_slope_continuously_reduces_tracking_request();
    test_backend_completion_changes_execution_budget_without_extra_taper();
    test_fixed_scene_replay_does_not_amplify_horizontal_observation();
    test_static_closed_loop_replay_does_not_repeat_horizontal_commands();
    test_latest_static_replay_does_not_amplify_horizontal_base();
    test_latest_physical_replay_brakes_before_horizontal_crossing();
    test_actual_game_superjump_current_common_translation_brakes_x();
    test_random_move_superjump_uses_available_x_integral_headroom();
    test_latest_random_move_tracking_x_uses_continuous_opening_evidence();
    test_current_random_move_tracking_consumes_source_time_opening_phase();
    test_current_random_move_conserves_nonzero_x_quantization();
    test_identified_x_plant_random_move_closes_physical_lag();
    test_identified_x_plant_holdout_does_not_cap_motion_at_position_error();
    test_latest_physical_opening_responsibility_reduces_x_lag();
    test_latest_automatic_tail_rejects_regressive_x_candidates();
    test_latest_physical_pixel_holdout_rejects_regressive_x_candidates();
    test_actual_game_semantic_landmark_does_not_gain_base_x_phase();
    test_tracking_derivative_separates_in_box_reference_from_common_translation();
    test_delayed_partial_visibility_closed_loop_preserves_real_reversals();
    test_delayed_partial_visibility_closed_loop_preserves_real_reversals(true);
    test_delayed_left_motion_quantizes_from_world_feedforward();
    test_tracking_pi_is_separate_from_prediction_projection();
    test_base_tracking_quantization_has_no_speed_threshold();
    test_delayed_tracking_distributes_subcount_x_without_touching_y();
    test_delayed_tracking_distributes_general_x_without_touching_y();
    test_delayed_tracking_subcount_residual_respects_output_lifecycle();
    test_delay_shaping_has_no_speed_threshold_before_prediction();
    test_prediction_state_is_invariant_to_roi_representation_scale();
    test_prediction_motion_evidence_pauses_on_repeated_coordinates();
    test_prediction_motion_evidence_rewarms_after_track_discontinuity();
    test_horizontal_partial_visibility_preserves_vertical_motion_evidence();
    test_vertical_prediction_reversal_rewarms_vertical_evidence();
    test_prediction_dominant_axis_is_invariant_to_anisotropic_roi_scale();
    test_prediction_direct_feedforward_has_no_absolute_velocity_mode();
    test_prediction_confirmed_stop_has_no_absolute_velocity_mode();
    test_prediction_stop_measurement_has_no_absolute_velocity_mode();
    test_tracking_public_point_is_independent_of_command_age();
    test_pending_command_age_uses_control_execution_time();
    test_tracking_pi_filters_axes_independently();
    test_prediction_uses_world_motion_without_inventory_projection();
    test_prediction_survives_short_world_motion_measurement_dips();
    test_prediction_motion_candidate_tolerates_one_low_sample();
    test_prediction_motion_axis_requires_confirmed_stop();
    test_prediction_closed_loop_keeps_visible_left_lead_without_pullback();
    test_horizontal_prediction_does_not_block_vertical_height_correction();
    test_vertical_pullback_hold_releases_while_horizontal_prediction_continues();
    test_prediction_pullback_timeout_has_no_absolute_velocity_mode();
    test_horizontal_prediction_rejects_delayed_vertical_camera_feedback();
    test_long_delay_prediction_distributes_horizontal_hold_command();
    test_real_cadence_prediction_closes_public_point_error();
    test_variable_real_cadence_prediction_closes_public_point_error();
    test_variable_real_cadence_prediction_closes_public_point_error(false);
    test_prediction_lead_is_stable_across_bursty_frame_intervals();
    test_prediction_release_offset_is_slew_limited();
    test_prediction_pullback_hold_releases_after_real_reversal();
    test_prediction_pullback_command_requires_causal_world_motion();
    test_prediction_inventory_brake_is_short_and_minimal();
    test_two_axis_command_reversal_passes_through_zero();
    test_integral_releases_on_reversal_and_static_settle();
    test_quantization_residual_cannot_reverse_after_crossing();
    test_tracking_public_point_stays_on_base_feature();
    test_control_step_cannot_cross_in_box_aim_point();
    test_public_base_and_prediction_geometry_are_separate();
    test_prediction_extends_current_base_without_inventory_projection();
    test_horizontal_prediction_startup_rejects_static_camera_feedback();
    test_prediction_never_changes_base_tracking_sequence();
    test_short_glide_preserves_base_tracking_hold();
    test_prediction_layer_keeps_base_tracking_hold_continuous();
    test_prediction_adds_continuous_delay_derived_lead();
    test_phase3_compressed_establishment_dual_track_and_vertical_prediction();
    test_preview_unlock_takeover_clears_negative_residual_and_avoids_startup_lag();
    test_prediction_bridges_intermittent_edge_jitter_dips();
    test_calibrated_vertical_plant_prevents_large_diagonal_overshoot_and_starvation();
    test_prediction_single_frame_inconsistent_bg_preserves_moving_residual();
    test_opposite_strafe_single_frame_inconsistent_bg_avoids_reverse_kick();
    test_corpse_collapse_releases_lock_without_affecting_crouch();
    test_corpse_fast_flat_and_low_head_only_collapse();
    test_kneeling_corpse_world_drop_and_height_memory_zone();
    test_recoil_mixed_aim_damps_jitter_and_caps_spray_transfer();

    Log::shutdown();
    if (failures != 0) {
        std::cerr << "Aim 测试失败数: " << failures << '\n';
        return 1;
    }
    std::cout << "Aim 测试全部通过。\n";
    return 0;
}
