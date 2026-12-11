#include "aim/aim.h"

#include "aim/aim_config_internal.h"
#include "aim/aim_prediction_internal.h"

#include "log/log.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

namespace {

// 固定 240 Hz 下 51 个连续观测约覆盖 0.21 秒。窗口长度用于分离短周期
// 人体轮廓形变与轨迹平移，不代表人物速度档位；拟合仍使用真实采集时间。
constexpr std::size_t kTrackHorizontalTrendSampleCount = 51;
constexpr std::size_t kTrackHorizontalTrendMinimumSampleCount = 5;
constexpr std::size_t kTrackHorizontalRawMotionSampleCount = 3;
// 新身份接管的工程候选过渡时间，不代表人类反应或物理到位时间。
// 只释放位置纠偏额度，不增加等待门禁或改变持续目标的运动维护。
constexpr float kTargetTransitionSeconds = 0.100f;
// 最近三次原始共同边的任一次仍达到旧预测的 25% 时，不把低屏幕运动
// 解释为预测失效。该比例只比较同一轨迹的观测/预测几何，不是速度档位。
constexpr float kTrackHorizontalRecentMotionMaximumPredictionRatio = 0.25f;
// 低观测运动只在旧方向历史 reference 已走过用户水平半内窗的 60% 时撤销预测，
// 避免正常匀速跟随在框中心附近被误当成停稳。
constexpr float kTrackHorizontalUnsupportedMotionMinimumAimRangeRatio = 0.60f;
// OLS 有效后，当前中心与趋势中心的 ROI 横向比例连续三次相差超过 2%
// 才切段。它是框中心相对稳定 ROI 的空间创新，不读取身体框宽高，也不
// 换算成像素/秒或人物速度档位；候选确认前与主趋势隔离。
constexpr float kTrackHorizontalTrendChangePointMaximumRoiWidthRatio = 0.02f;
constexpr std::size_t kTrackHorizontalTrendChangePointConfirmSampleCount = 3;

struct Observation {
    float x1 = 0.0f;
    float y1 = 0.0f;
    float x2 = 0.0f;
    float y2 = 0.0f;
    float aim_x = 0.0f;
    float aim_y = 0.0f;
    float aim_ratio_x = 0.5f;
    float aim_ratio_y = 0.5f;
    float confidence = 0.0f;
    bool head_only = false;
    bool aim_from_head = false;
    bool head_aim = false;
};

struct HorizontalTrendHistory {
    std::array<std::chrono::steady_clock::time_point,
               kTrackHorizontalTrendSampleCount> captured_at{};
    std::array<float, kTrackHorizontalTrendSampleCount> center_x_ratio{};
    std::size_t next = 0;
    std::size_t count = 0;
};

struct HorizontalTrendChangePoint {
    std::array<std::chrono::steady_clock::time_point,
               kTrackHorizontalTrendChangePointConfirmSampleCount>
        captured_at{};
    std::array<float,
               kTrackHorizontalTrendChangePointConfirmSampleCount>
        center_x_ratio{};
    float side = 0.0f;
    std::size_t count = 0;
};

struct HorizontalRawMotionHistory {
    std::array<float, kTrackHorizontalRawMotionSampleCount>
        velocity_x{};
    std::size_t next = 0;
    std::size_t count = 0;
};

struct AxisMotionEvidence {
    std::chrono::steady_clock::time_point last_at{};
    float last_position_ratio = 0.0f;
    float consistent_elapsed_seconds = 0.0f;
    float consistent_displacement_ratio = 0.0f;
    float zero_gap_elapsed_seconds = 0.0f;
    float direction = 0.0f;
    bool initialized = false;
};

struct HorizontalDirectionHistory {
    std::array<float, kTrackHorizontalTrendSampleCount> center_x_ratio{};
    std::array<float, kTrackHorizontalTrendSampleCount> center_y_ratio{};
    std::size_t next = 0;
    std::size_t count = 0;
    double travelled_distance_x = 0.0;
    double travelled_distance_y = 0.0;
    AxisMotionEvidence motion_x{};
    AxisMotionEvidence motion_y{};
};

// 只在当前匹配的身体观测上有效。参考点与可见窗口分开保存，历史宽度
// 只能重建身体位置，不能扩大本帧允许瞄准的可见区域。
struct CurrentBodyAnchor {
    float x = 0.0f;
    float visible_min_x = 0.0f;
    float visible_max_x = 0.0f;
};

struct Track {
    std::uint64_t id = 0;
    TrackState state = TrackState::TENTATIVE;
    float x1 = 0.0f;
    float y1 = 0.0f;
    float x2 = 0.0f;
    float y2 = 0.0f;
    // 历史水平估计器的内部 reference。它只服务速度、遮挡历史和
    // prediction 库存，不再冒充当前帧可观测的基础瞄点。
    float horizontal_reference_x = 0.0f;
    float aim_y = 0.0f;
    float aim_ratio_x = 0.5f;
    float aim_ratio_y = 0.5f;
    float vx = 0.0f;
    float vy = 0.0f;
    float confidence = 0.0f;
    int hits = 0;
    int lost_frames = 0;
    bool predicted = false;
    bool head_only = false;
    bool aim_from_head = false;
    bool head_aim = false;
    float prediction_dt = 1.0f / 240.0f;
    std::chrono::steady_clock::time_point state_at{};
    int shape_deformation_x_frames = 0;
    int shape_deformation_y_frames = 0;
    int horizontal_center_trend_frames = 0;
    int partial_visibility_x_frames = 0;
    float partial_visibility_x_side = 0.0f;
    float accepted_partial_visibility_x_width = 0.0f;
    float accepted_partial_visibility_x_side = 0.0f;
    float partial_visibility_x_reference_width = 0.0f;
    int horizontal_velocity_isolation_frames = 0;
    int horizontal_trend_observation_isolation_frames = 0;
    int horizontal_maneuver_frames = 0;
    float horizontal_maneuver_direction = 0.0f;
    // 当前相邻观测的带符号两边共同平移一致性，范围 [-1, 1]。轨迹变点
    // 继续消费这份新鲜原始几何，不读取人物像素速度或当前框宽。
    float horizontal_translation_evidence_x = 0.0f;
    // tracking X 世界运动观察器消费的三观测鲁棒共同边一致性。当前帧
    // 原始共同边必须与三点中值同向，因此静止、符号反转和语义切换会
    // 自然归零；中值只修复单帧边界幅值噪声，不能凭历史伪造平移。
    float horizontal_control_translation_evidence_x = 0.0f;
    // 保留相邻原始框边位移，供 Runtime 报告精确复盘，并为 tracking X
    // closing 提供当前帧对的因果共同平移；语义切换/缺帧时立即归零。
    float horizontal_raw_left_motion_x = 0.0f;
    float horizontal_raw_right_motion_x = 0.0f;
    float last_observation_x1 = 0.0f;
    float last_observation_x2 = 0.0f;
    float last_observation_aim_x = 0.0f;
    std::chrono::steady_clock::time_point last_observation_at{};
    std::uint64_t last_observation_sequence = 0;
    std::uint64_t last_observation_epoch = 0;
    std::uint64_t raw_previous_sequence = 0;
    std::uint64_t raw_previous_epoch = 0;
    std::chrono::steady_clock::time_point raw_previous_at{};
    bool raw_observation_pair_valid = false;
    bool horizontal_observation_initialized = false;
    bool last_observation_head_only = false;
    bool horizontal_trend_rebuilding_from_partial = false;
    bool partial_visibility_x_recovery_pending = false;
    int pose_deformation_y_frames = 0;
    HorizontalTrendHistory horizontal_trend{};
    HorizontalTrendChangePoint horizontal_trend_change{};
    HorizontalRawMotionHistory horizontal_raw_motion{};
    HorizontalDirectionHistory horizontal_direction{};
    // predict_tracks() 实际经过二维限幅后写入历史 reference 的 X 位移。反向快通道
    // 需要用它计算旧预测与新观测的精确差额，不能用 vx*dt 近似限幅结果。
    float predicted_motion_x = 0.0f;
    // 连续低观测运动撤销旧 X 预测的渐入时长；只在同一匹配轨迹内跨帧
    // 保留，语义切换、重新获得运动支持或丢帧时立即清零。
    float horizontal_prediction_unsupported_seconds = 0.0f;
    // 只读保存当前帧关联后的原始 Observation；每帧预测前清空，避免把
    // 丢框时的状态外推误报成新检测。
    bool matched_observation_valid = false;
    float matched_observation_x1 = 0.0f;
    float matched_observation_y1 = 0.0f;
    float matched_observation_x2 = 0.0f;
    float matched_observation_y2 = 0.0f;
    bool matched_observation_head_only = false;
    bool matched_observation_aim_from_head = false;
    std::optional<CurrentBodyAnchor> current_body_anchor;
};

struct IssuedCommand {
    std::uint64_t sequence = 0;
    std::chrono::steady_clock::time_point issued_at{};
    std::chrono::steady_clock::time_point backend_completed_at{};
    float dx_counts = 0.0f;
    float dy_counts = 0.0f;
    bool backend_completed = false;
};

// 零延迟同刻截图先于本帧发行；用序列边界而非时间 epsilon。
bool zero_anchor_command_visible(std::chrono::steady_clock::time_point effect,
        std::uint64_t command_sequence, std::chrono::steady_clock::time_point capture,
        std::uint64_t source_sequence, bool zero_delay) noexcept {
    return effect < capture || (effect == capture &&
        (!zero_delay || command_sequence < source_sequence));
}

// 仅记录模型历史覆盖水位；不表示后端确认或真实物理执行。
struct ZeroAnchorHistoryCoverage {
    std::chrono::steady_clock::time_point first_issued_at{};
    std::uint64_t first_sequence = 0;
    std::chrono::steady_clock::time_point evicted_latest_at{};
    std::uint64_t evicted_latest_sequence = 0;
    bool initialized = false;
    bool evicted = false;
};
// 已逐出事件全部在前 source 之前可见时，保留环足以完整审查该帧对。
template<std::size_t Capacity>
bool source_pair_has_proven_zero_commands(const AimFrame& frame, const Track& track,
        float delay_ms, const std::array<IssuedCommand, Capacity>& commands,
        std::size_t next, std::size_t count, const ZeroAnchorHistoryCoverage& coverage) noexcept {
    if (!track.raw_observation_pair_valid ||
        track.raw_previous_epoch != frame.observation_epoch ||
        frame.captured_at <= track.raw_previous_at ||
        track.horizontal_raw_left_motion_x != 0.0f ||
        track.horizontal_raw_right_motion_x != 0.0f ||
        !std::isfinite(delay_ms) || delay_ms < 0.0f || count == 0 || count > Capacity || !coverage.initialized)
        return false;
    const auto delay = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<float>(delay_ms / 1000.0f));
    if (!zero_anchor_command_visible(coverage.first_issued_at + delay, coverage.first_sequence,
            track.raw_previous_at, track.raw_previous_sequence, delay_ms == 0.0f))
        return false;
    if (coverage.evicted && !zero_anchor_command_visible(
            coverage.evicted_latest_at + delay, coverage.evicted_latest_sequence,
            track.raw_previous_at, track.raw_previous_sequence, delay_ms == 0.0f))
        return false;
    // D从控制发行时刻计起；回执只确认计数，不能从完成时刻再次启动D。
    for (std::size_t offset = 0; offset < count; ++offset) {
        const auto& entry = commands[(next + Capacity - 1U - offset) % Capacity];
        const auto effect = entry.issued_at + delay;
        const bool before = zero_anchor_command_visible(effect, entry.sequence,
            track.raw_previous_at, track.raw_previous_sequence, delay_ms == 0.0f);
        const bool now = zero_anchor_command_visible(effect, entry.sequence,
            frame.captured_at, frame.sequence, delay_ms == 0.0f);
        if (!before && now && entry.dx_counts != 0.0f) return false;
    }
    return true;
}

// 返回空表示历史不足；不能把缺项当作模型真零，调用者保留原回退。
template<std::size_t Capacity>
std::optional<float> source_pair_command_sum_x(const AimFrame& frame, const Track& track,
        float delay_ms, const std::array<IssuedCommand, Capacity>& commands,
        std::size_t next, std::size_t count, const ZeroAnchorHistoryCoverage& coverage) noexcept {
    if (!track.raw_observation_pair_valid || track.raw_previous_epoch != frame.observation_epoch ||
        frame.captured_at <= track.raw_previous_at || !std::isfinite(delay_ms) || delay_ms < 0.0f ||
        count == 0 || count > Capacity || !coverage.initialized) return std::nullopt;
    const auto delay = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<float>(delay_ms / 1000.0f));
    if (!zero_anchor_command_visible(coverage.first_issued_at + delay, coverage.first_sequence,
            track.raw_previous_at, track.raw_previous_sequence, delay_ms == 0.0f)) return std::nullopt;
    if (coverage.evicted && !zero_anchor_command_visible(coverage.evicted_latest_at + delay,
            coverage.evicted_latest_sequence, track.raw_previous_at, track.raw_previous_sequence,
            delay_ms == 0.0f)) return std::nullopt;
    double sum = 0.0;
    // 与零锚共用控制起点和精确source可见性，不按插入顺序提前退出。
    for (std::size_t offset = 0; offset < count; ++offset) {
        const auto& entry = commands[(next + Capacity - 1U - offset) % Capacity];
        const auto effect = entry.issued_at + delay;
        const bool before = zero_anchor_command_visible(effect, entry.sequence,
            track.raw_previous_at, track.raw_previous_sequence, delay_ms == 0.0f);
        const bool now = zero_anchor_command_visible(effect, entry.sequence,
            frame.captured_at, frame.sequence, delay_ms == 0.0f);
        if (!before && now) sum += entry.dx_counts;
    }
    if (!std::isfinite(sum) || std::fabs(sum) > std::numeric_limits<float>::max()) return std::nullopt;
    return static_cast<float>(sum);
}

struct PendingIssuedCommandInventory {
    float net_x = 0.0f;
    float net_y = 0.0f;
    float absolute_x = 0.0f;
    float absolute_y = 0.0f;
    float backend_completed_weighted_x = 0.0f;
    bool has_positive_x = false;
    bool has_negative_x = false;
};

constexpr float kInvalidAssignmentCost = 1000000.0f;
constexpr float kUnmatchedAssignmentCost = 1.05f;
constexpr float kSelectedTrackIdentityBias = 0.15f;
// 关联矩阵的未匹配竞争比选择器多一层：多个已确认轨迹会争夺同一个
// 观测。当前锁定获得五分之一归一化代价的软优先权；仍远低于无匹配
// 代价，且明显更优的真实目标可以胜出，不做 selected-first 硬绑定。
constexpr float kSelectedTrackAssociationBias = 0.20f;
constexpr float kTrackPositionAlphaHigh = 0.72f;
constexpr float kTrackPositionAlphaLow = 0.45f;
constexpr float kTrackVelocityBetaHigh = 0.10f;
constexpr float kTrackVelocityBetaLow = 0.04f;
// 控制点只立即跟随框两条对边的共同位移；边缘分歧代表宽高/姿态形变，
// 框内偏移使用独立低增益校正。这样真实平移仍使用原位置增益，不额外引入滞后。
constexpr float kTrackAimShapeAlphaHigh = 0.12f;
constexpr float kTrackAimShapeAlphaLow = 0.06f;
// 超级跳平移+交替姿态夹具中，0.50 把跟随误差 P95/误差二阶 P95 收敛到
// 4.62/4.28 px，同时仍通过静止轮廓形变抑振；更低值增加真实平移滞后，
// 更高值开始把交替轮廓写回基础点。它是连续增益，不产生状态边界。
constexpr float kTrackAimVerticalShapeAlpha = 0.50f;
// 人物姿态可能让检测框两条对边连续多帧同向摆动，单靠“对边反向即形变”
// 或“中心逐帧反号”都无法识别。有明确尺度变化且中心创新仍属于小尺度时，
// 保护基础锚点；尺度证据消失后按固定保持窗口恢复。X 在宽高共同形变时
// 使用原始身体中心的时间趋势，避免依赖 head 是否闪断或人物速度档位。
constexpr float kTrackCoherentDeformationMaximumTargetDiagonal = 0.04f;
constexpr float kTrackCoherentDeformationMinimumShapeChangeTargetDiagonal =
    0.0005f;
constexpr float kTrackCoherentDeformationMinimumShapeChangePixels = 0.05f;
// 左/右半身裁切通常表现为一条边基本稳定、另一条边明显内缩。只比较两边
// 残差比例，不使用像素速度；对称缩放不会误入该分支。
constexpr float kTrackPartialVisibilityStableEdgeMaximumResidualRatio = 0.25f;
constexpr float kTrackPartialVisibilityMaximumWidthRatio = 0.75f;
// 单侧截断连续三帧才接受为新的可见框几何。前两帧约 8.3 ms（240 Hz）
// 保留既有水平框；该计数只看几何连续性，不按人物像素速度分档。
constexpr int kTrackPartialVisibilityConfirmFrames = 3;
// 实机姿态同向形变可持续 3～10 帧；保护必须覆盖完整形变窗口，真实平移仍由
// stable_motion_residual 和速度估计独立推进。
constexpr int kTrackCoherentDeformationHoldFrames = 10;
// X 轴姿态段由固定时间窗几何趋势更新；首四个样本沿用共同边缘位移。
// Y 不引入长窗，继续沿用本轮前的跳跃保护状态机，避免扩大改动范围。
constexpr float kTrackDeformationVelocityBetaScaleMinimum = 0.08f;
constexpr float kTrackDeformationVelocityBetaScaleMaximum = 0.40f;
// X 的共同边创新比长窗斜率更及时，但姿态占主导时需要更低底噪增益。
// 该插值只读取无量纲边缘一致性，不是人物速度阈值。
constexpr float kTrackHorizontalVelocityBetaScaleMinimum = 0.02f;
constexpr float kTrackHorizontalVelocityBetaScaleMaximum = 1.00f;
// 共同平移占相邻两边变化至少 70% 时，原始观测才算提供了可信物理方向。
// 该无量纲置信度同时服务于机动切段和控制器位置兜底：姿态同时改变框宽时
// 会自然降权，固定框/真实整体平移保持为 1，不使用框宽或像素速度。
constexpr float kHorizontalTranslationEvidenceConsistencyMinimum = 0.70f;
// 三个同侧候选确认后，以候选首尾中心的真实时间斜率小幅播种 vx，补回
// 候选隔离造成的两帧响应空窗；其余响应仍由共同边快通道连续完成，避免
// 一次切段把完整斜率作为速度阶跃写入延迟投影。
constexpr float kTrackHorizontalManeuverVelocitySeedGain = 0.15f;
// 长窗斜率以 25 ms 时间常数只作低频锚；同帧共同边创新提供额外快通道，
// 变点候选期间两者都被隔离，避免旧趋势或候选回弹直接进入 vx。
constexpr float kTrackHorizontalVelocityAnchorGainPerSecond = 40.0f;
// 变点/半身候选撤回后，关联框仍需数帧从异常几何回到主轨迹。隔离期只
// 保留既有 vx，不把回弹残差除以 dt；固定帧数描述观测语义，不判断速度。
constexpr int kTrackHorizontalVelocityIsolationFrames = 5;
// 三帧中值共同边位移与当前观测相差超过 2% ROI 时，当前及后续两个观测
// 不进入趋势位置窗。固定三次观测覆盖异常本体、持续帧与恢复边沿；判断量
// 是 ROI 中心比例，不按人物像素速度或框宽划档。
constexpr int kTrackHorizontalTrendObservationIsolationFrames = 3;
// ROI 中心创新连续三帧同向后，固定 10 帧开放共同边快通道。它描述已确认
// 运动段的时间证据；单/双帧异常不会触发。快通道按两边共同平移的一致性
// 连续降权，不锁死首次方向，因此窗口内的真实二次换向仍能及时进入状态。
constexpr int kTrackHorizontalManeuverFrames = 10;
constexpr float kMaxTrackSpeedDiagonalsPerSecond = 6.0f;
constexpr float kMaxObservationAgeSeconds = std::chrono::duration<float>(AimFrame::kObservationHorizon).count();
// 比例控制对恒速目标必然保留与速度成正比的稳态误差。积分项只补偿这部分
// 基础前馈观察器：状态单位为 counts/frame。历史命令补回相机自运动后，
// 屏幕相对速度才代表世界目标运动；低通增益按真实帧间隔计算，避免帧率变化
// 改变收敛速度。独立上限覆盖实测维持命令，但不允许生成无界物理输入。
constexpr float kControllerFeedforwardObserverGainPerSecond = 20.0f;
// 轨迹速度是平滑后的估计值，存在一个采样窗口的幅值损失；有限补偿只作用
// 于观察器测量，不改变比例项或物理命令上限。
constexpr float kControllerFeedforwardVelocityScale = 2.00f;
constexpr float kControllerMovingHoldBiasMaximumCounts = 0.15f;
constexpr float kControllerFeedforwardLeakPerSecond = 1.5f;
// 第八轮真实 KMBOX 命令 P50/P95 为 3/4 counts；基础保持量低于维持速度
// 本身时，比例项必须永久保留数像素误差才能补足差额。上限覆盖实测 P95，
// 方向过零和静止确认仍负责释放历史保持量。
constexpr float kControllerFeedforwardMaximumCounts = 4.0f;
constexpr float kControllerIntegralMinimumErrorPixels = 2.0f;
constexpr std::size_t kControllerCommandHistoryCapacity = 64;
constexpr float kControllerCommandHistoryMaximumAgeSeconds = 0.10f;
// 第十四轮真实序列中，15 ms 窗口内约 15% 的命令位移足以解释基础点
// 随后越过准星的幅度。这里只用于保守预测在途位移，不改变鼠标标定。
constexpr float kControllerPendingCommandResponse = 0.15f;
// tracking 的命令和图像误差来自同一个闭环，不能把二者相关性直接当作
// 鼠标 plant。prediction 关闭时改由图像误差上的泄漏 PI 产生维持量：
// 12/s 的积分建立约覆盖真实 15 ms 延迟后的数个采样，6/s 泄漏在静止后
// 约 116 ms 衰减一半。Y 保留既有 4 counts 状态边界；X 不再沿用旧场景
// P95 推导出的次级天花板，而由既有每帧物理向量上限、Y 优先分配与
// back-calculation 共同约束。所有常量均使用真实 dt，不读取目标速度、
// 框尺度或游戏类型。
constexpr float kTrackingIntegralGainPerSecond = 12.0f;
constexpr float kTrackingIntegralLeakPerSecond = 6.0f;
constexpr float kTrackingAntiWindupGainPerSecond = 30.0f;
constexpr float kTrackingVerticalIntegralMaximumCounts = 4.0f;
// 20260901 RandomMove sidecar 用左右背景独立光流辨识出的 X plant：四段
// 非相邻留出集的稳态响应为 0.5199～0.5219 source px/count，主响应位于
// 第 3 个 240 Hz 样本。这里不把目标框与闭环命令的相关性当 plant；只用
// 该独立响应从目标框共同平移中扣除相机运动，再按真实 dt 连续估计当前
// 目标运动。8 ms 是 8/15/20 ms 留出候选中在三段 plant 闭环取得最低
// X P95 且保持既有反向合同的连续滤波时间常数，不是速度档。
// 该标定条件的名义物理响应保持 source px/count，不随 UI 位置比例 CPP 改变。
// ROI 表示缩放由 frame.source_pixels_per_roi_pixel_x 独立转换。
constexpr float kTrackingPlantSourcePixelsPerCountX = 0.5215f;
constexpr float kTrackingTargetMotionFilterTimeSeconds = 0.008f;
// source-time 误差斜率同时服务 opening 相位补偿与 closing 带限阻尼。
// 20 ms 一阶滤波覆盖已观测的 4～5 帧反馈时间尺度；closing 的 2 ms
// 导数增益仍把高频等效增益限制为比例项的 10%。opening 只使用本帧
// observation age；配置输出延迟已由 pending/inventory 单独表达，不能
// 在这里重复计入。不另设速度档或固定运动阈值。
constexpr float kTrackingErrorDerivativeFilterTimeSeconds = 0.020f;
constexpr float kTrackingErrorDerivativeGainSeconds = 0.002f;
// 40 ms 窗口内的 pending 总和会按命令逐帧阶跃；0.12 只平滑隐藏库存
// 投影，使实测 8～10 帧命令反馈周期内逐步制动，不改变公开 prediction 点或
// 用户配置的 0.475 基础控制平滑。
constexpr float kPredictionPendingProjectionResponse = 0.12f;
// 高频闭环已有足够多的延迟窗口样本供基础观察器工作；真实 Run 的控制
// 节奏会在 68～119 Hz 间变化，40 ms 窗口仅剩 3～5 个离散命令。低于
// 125 Hz 时改用同源世界速度维持量，避免刚好跨过 100 Hz 后再次退回持续
// 位置误差；240 Hz 高频路径保持原观察器。
constexpr float kPredictionDirectFeedforwardMinimumDeltaSeconds = 0.008f;
// 119 Hz 真实 Run 中平均命令仍约等于公开误差的 0.4 倍比例量，
// 说明离散世界速度维持量仍有小幅损失。1.10 只校正低频同源前馈，
// 不放大公开 prediction 点、Y 轴或 240 Hz 基础观察器路径。
constexpr float kPredictionDirectFeedforwardScale = 1.10f;
// 最新真机 Run 仍把“最多两帧”预算用满，8 帧 +1 count 全部背离
// 当前公开 prediction 点。超额在途命令已由隐藏控制锚提前制动，公开点
// 保持带外不再允许额外反向物理命令，只停发等待已在途库存反馈。
constexpr int kPredictionOppositePublicBrakeMaximumFrames = 0;
// prediction 从已经完成基础延迟补偿的点继续向前推 1.5 个控制延迟。
// 真机 Run 20260809-234450 证明半个时域的最终点虽比基础点向前 2.75 px，
// 但仍不足以覆盖 3.21 px 的比例控制稳态误差；合成闭环中的一个完整时域
// 也只让基础点领先 0.52 px，仍低于可见门槛。1.5 倍只积分独立世界速度，
// 不反读会被自身输出放大的延迟向量。
constexpr float kPredictionAdditionalHorizonScale = 1.50f;
// 控制延迟描述 KMBOX 命令到画面反馈的时域；几何投影只描述当前轨迹在
// 画面中的短时外推，两者不能被同一个配置值同时放大。prediction 保持
// 已验证的双轴 16 ms 基准。
constexpr float kGeometricProjectionMaximumSeconds = 0.016f;
// 基础前馈服务于每帧跟随，响应不能为 prediction 稳定方向降速。
// prediction 单独使用慢速世界运动状态：持续运动低通，静止时快速释放。
// 这个状态只读取基础前馈，绝不回写轨迹、基础控制点或基础控制器。
constexpr float kPredictionWorldMotionGainPerSecond = 2.0f;
constexpr float kPredictionWorldMotionReleasePerSecond = 120.0f;
// 世界速度低通仍可能遇到 Provider/NDI 突发交付、几何上限切入或基础前馈
// 量化边沿。最终预测偏移单独按目标对角线/秒限速，保证基础点不动的同时
// 阻止预测点一帧从半程跳到几何上限。1.5 diagonals/s 在 240 Hz、约 100 px
// 人物框下每帧最多约 0.63 px，不改变稳定提前距离。
constexpr float kPredictionOffsetMaximumSlewDiagonalsPerSecond = 1.5f;
// prediction 退出后反拉保持只用于跨越短暂的相机反馈低谷；Y 轴单次保持
// 持续超过 300 ms 时必须释放，才能让基础点把准星带回配置高度。
constexpr float kPredictionPullbackHoldTimeoutSeconds = 0.30f;
// 历史 release 合同按名义 240 Hz 连续 12 个采样确认停止，对应 50 ms；
// 这是旧合同的时间表达，不是实测帧间隔分布。旧 frames read 保留给后续
// release/F2 迁移；candidate 原始几何证据的空洞不得比已建立状态更长。
constexpr int kPredictionStaticReleaseConfirmFrames = 12;
constexpr float kPredictionStaticReleaseConfirmSeconds = 12.0f / 240.0f;
// 世界运动只在独立慢速状态形成至少四分之一 count 的稳定维持量后
// 才可用于 prediction；更小残余属于静止收敛和量化噪声，禁止强行前探。
constexpr float kPredictionWorldMotionMinimumCounts = 0.25f;
// 最新 MoveLeft 真机 Run 中，首次水平 prediction 在锁定后通常仍等待完整
// 250 ms 运动确认，一个测量断续段甚至延长到约 600 ms。120 ms 反事实会
// 让既有闭环在停止边界新增经零反转，最终 X 轴取最小通过值 150 ms：它仍
// 覆盖 40/44 ms 命令反馈窗三倍以上和实测 3～10 帧姿态段，但不会把首次
// 可见提前推迟到目标已接近准星之后。Y 轴保留 250 ms，继续隔离已经复现过的
// 归位相机反馈伪运动；已建立后的低谷和停止仍由原有 12 帧释放状态机处理。
constexpr float kPredictionHorizontalMotionEstablishmentSeconds = 0.15f;
constexpr float kPredictionVerticalMotionEstablishmentSeconds = 0.25f;
// 首次确认只容忍一个低于 0.25 count 的采样空洞。四帧容错的
// 真机反事实未缩短首次进入，因此撤回；连续第二个低谷仍清空累计，
// 不能把断续相机反馈拼成真实运动。
constexpr int kPredictionEstablishmentLowMotionGraceFrames = 1;
// 既有 10 ms public hysteresis 夹具把重入连续确认固定为 4 个采样；
// 这里恢复为 40 ms 状态驻留，不把合同重新绑定到任何采集 Hz。
constexpr auto kPredictionLeadReentryDuration =
    std::chrono::milliseconds(40);
// 同一 10 ms public 夹具的 5 个 centered 确认恢复为 50 ms；只在
// 当前真实观测仍位于旧 lead 轴中心范围时累计。
constexpr auto kPredictionLeadRearmCenteredDuration =
    std::chrono::milliseconds(50);
// 正确方向的提前量也不能在观察器刚建立时整段跳入。按真实 dt 在约 33 ms
// 内线性渐入，避免 prediction 状态变化绕过物理命令阶跃门禁。
constexpr float kPredictionLeadRampPerSecond = 30.0f;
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
    // 两条对边同向移动的重叠部分才能确定为人物平移；相反方向或仅单边
    // 变化属于框尺度/轮廓形变，不能立即写入控制点和轨迹速度。
    if (first_residual * second_residual <= 0.0f) return 0.0f;
    return std::copysign(
        std::min(std::abs(first_residual), std::abs(second_residual)),
        first_residual);
}

struct HorizontalTrendEstimate {
    bool valid = false;
    float position_ratio = 0.0f;
    float velocity_ratio = 0.0f;
};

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

    // 端点局部线性回归相当于因果的一阶 Savitzky-Golay 趋势估计：
    // 前五帧后使用增长窗口及时跟随，满 51 帧后衰减窗口内的短周期轮廓
    // 摆动；匀速平移不论快慢都保留原斜率。时间先减去最新采集时刻，
    // 避免 steady_clock 大数损失精度。
    const std::size_t oldest =
        (history.next + kTrackHorizontalTrendSampleCount - history.count) %
        kTrackHorizontalTrendSampleCount;
    const std::size_t newest =
        (history.next + kTrackHorizontalTrendSampleCount - 1) %
        kTrackHorizontalTrendSampleCount;
    const auto reference_time = history.captured_at[newest];
    double mean_time = 0.0;
    double mean_position = 0.0;
    for (std::size_t offset = 0;
         offset < history.count; ++offset) {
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
    for (std::size_t offset = 0;
         offset < history.count; ++offset) {
        const std::size_t index =
            (oldest + offset) % kTrackHorizontalTrendSampleCount;
        const double time = std::chrono::duration<double>(
            history.captured_at[index] - reference_time).count();
        const double centered_time = time - mean_time;
        covariance += centered_time *
            (static_cast<double>(history.center_x_ratio[index]) -
             mean_position);
        time_variance += centered_time * centered_time;
    }
    if (time_variance <= std::numeric_limits<double>::epsilon()) return {};

    const double velocity = covariance / time_variance;
    const double latest_position = mean_position - velocity * mean_time;
    const double projection_seconds = std::chrono::duration<double>(
        estimated_at - reference_time).count();
    const double position = latest_position + velocity * projection_seconds;
    if (!std::isfinite(position) || !std::isfinite(velocity)) return {};
    return {true, static_cast<float>(position),
            static_cast<float>(velocity)};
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
    const float displacement_epsilon =
        std::numeric_limits<float>::epsilon();
    // 坐标量化会在真实单调运动中产生重复样本。零位移只暂停本样本，
    // 并在下方推进时间/位置锚；但空洞达到已建立 prediction 的历史
    // release 时域后，旧方向已不再是当前因果证据。失序时间与真实反向
    // 仍由各自分支重置。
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
        if (evidence.zero_gap_elapsed_seconds >=
            kPredictionStaticReleaseConfirmSeconds) {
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
                static_cast<double>(
                    history.center_x_ratio[second_oldest]) -
                static_cast<double>(
                    history.center_x_ratio[history.next]));
            history.travelled_distance_y -= std::fabs(
                static_cast<double>(
                    history.center_y_ratio[second_oldest]) -
                static_cast<double>(
                    history.center_y_ratio[history.next]));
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
    history.next =
        (history.next + 1) % kTrackHorizontalTrendSampleCount;
    history.count = std::min(
        history.count + 1, kTrackHorizontalTrendSampleCount);
    update_axis_motion_evidence(
        history.motion_x, center_x_ratio, captured_at);
    update_axis_motion_evidence(
        history.motion_y, motion_center_y_ratio, captured_at);
}

bool axis_motion_is_consistent_for(
        const Track& track, bool vertical,
        float minimum_seconds,
        float minimum_displacement_ratio) noexcept {
    const AxisMotionEvidence& evidence = vertical
        ? track.horizontal_direction.motion_y
        : track.horizontal_direction.motion_x;
    const float velocity = vertical ? track.vy : track.vx;
    return evidence.initialized &&
        evidence.consistent_elapsed_seconds > 0.0f &&
        evidence.consistent_elapsed_seconds >= minimum_seconds &&
        std::fabs(evidence.consistent_displacement_ratio) >=
            minimum_displacement_ratio &&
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
    const double travelled_distance =
        std::max(0.0, history.travelled_distance_x);
    if (travelled_distance <= std::numeric_limits<double>::epsilon()) {
        return 0.0f;
    }
    const double net_distance = std::fabs(
        static_cast<double>(history.center_x_ratio[newest]) -
        static_cast<double>(history.center_x_ratio[oldest]));
    return static_cast<float>(std::clamp(
        net_distance / travelled_distance, 0.0, 1.0));
}

float horizontal_direction_path_share(const Track& track) noexcept {
    const HorizontalDirectionHistory& history = track.horizontal_direction;
    const double travelled_x = std::max(0.0, history.travelled_distance_x);
    const double travelled_y = std::max(0.0, history.travelled_distance_y);
    const double travelled = travelled_x + travelled_y;
    if (travelled <= std::numeric_limits<double>::epsilon()) return 1.0f;
    return static_cast<float>(std::clamp(
        travelled_x / travelled, 0.0, 1.0));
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
    if (change.count >=
        kTrackHorizontalTrendChangePointConfirmSampleCount) {
        return;
    }
    change.captured_at[change.count] = captured_at;
    change.center_x_ratio[change.count] = center_x_ratio;
    ++change.count;
}

void commit_horizontal_trend_change_point(Track& track) noexcept {
    const HorizontalTrendChangePoint change =
        track.horizontal_trend_change;
    reset_horizontal_trend(track);
    for (std::size_t index = 0; index < change.count; ++index) {
        append_horizontal_trend(
            track, change.captured_at[index],
            change.center_x_ratio[index]);
    }
}

void reset_horizontal_raw_motion(Track& track) noexcept {
    track.horizontal_raw_motion.next = 0;
    track.horizontal_raw_motion.count = 0;
}

void append_horizontal_raw_motion(Track& track,
                                  float velocity_x) noexcept {
    HorizontalRawMotionHistory& history = track.horizontal_raw_motion;
    history.velocity_x[history.next] = velocity_x;
    history.next =
        (history.next + 1) % kTrackHorizontalRawMotionSampleCount;
    history.count = std::min(
        history.count + 1, kTrackHorizontalRawMotionSampleCount);
}

float median_horizontal_raw_velocity_x(const Track& track) noexcept {
    const HorizontalRawMotionHistory& history = track.horizontal_raw_motion;
    if (history.count < kTrackHorizontalRawMotionSampleCount) {
        return track.vx;
    }
    const float first = history.velocity_x[0];
    const float second = history.velocity_x[1];
    const float third = history.velocity_x[2];
    return first + second + third -
        std::min({first, second, third}) -
        std::max({first, second, third});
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
        maximum_motion_ratio /
            kTrackHorizontalRecentMotionMaximumPredictionRatio,
        0.0f, 1.0f);
}

float normalized_position(float value, float minimum,
                          float maximum) noexcept {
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
    return track.x1 + (track.x2 - track.x1) *
        std::clamp(track.aim_ratio_x, 0.0f, 1.0f);
}

// 目标数通常很小，但贪心边排序仍会在交叉和遮挡场景受输入顺序影响。
// 这里使用经典匈牙利算法求全局最小代价，并通过虚拟行列显式表达未匹配。
std::vector<int> minimum_cost_assignment(
        const std::vector<std::vector<float>>& costs) {
    if (costs.empty()) return {};
    const std::size_t row_count = costs.size();
    const std::size_t column_count = costs.front().size();
    if (column_count == 0) return std::vector<int>(row_count, -1);

    // 每个真实行和真实列都需要独立的虚拟未匹配槽；只补到 max(rows, cols)
    // 会在方阵且所有候选都被门控时被迫接受一条非法边。
    const std::size_t size = row_count + column_count;
    std::vector<std::vector<double>> square(
        size + 1, std::vector<double>(size + 1, 0.0));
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
    // 每次调用独占最小代价工作区；逐增广行重置，避免反复分配。
    std::vector<double> minimum(size + 1);
    for (std::size_t row = 1; row <= size; ++row) {
        matched_row[0] = row;
        std::size_t column = 0;
        std::fill(minimum.begin(), minimum.end(),
                  std::numeric_limits<double>::max());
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

} // namespace

struct Aim::Impl {
    explicit Impl(const AimConfig& value) : config(value) {}

    struct ElapsedDwell final {
        ElapsedDwell() noexcept = default;
        ElapsedDwell(const ElapsedDwell&) = delete;
        ElapsedDwell& operator=(const ElapsedDwell&) = delete;
        ElapsedDwell(ElapsedDwell&&) = delete;
        ElapsedDwell& operator=(ElapsedDwell&&) = delete;

        [[nodiscard]] bool observe_qualifying_sample(
                std::chrono::steady_clock::time_point captured_at,
                std::chrono::steady_clock::duration required_duration) noexcept {
            if (!started_) {
                started_ = true;
                started_at_ = captured_at;
                last_captured_at_ = captured_at;
            } else if (captured_at <= last_captured_at_) {
                started_at_ = captured_at;
                last_captured_at_ = captured_at;
                return false;
            } else {
                last_captured_at_ = captured_at;
            }
            return captured_at - started_at_ >= required_duration;
        }

        void reset() noexcept {
            started_ = false;
            started_at_ = {};
            last_captured_at_ = {};
        }

    private:
        bool started_ = false;
        std::chrono::steady_clock::time_point started_at_{};
        std::chrono::steady_clock::time_point last_captured_at_{};
    };

    struct DirectionalElapsedDwell final {
        DirectionalElapsedDwell() noexcept = default;
        DirectionalElapsedDwell(const DirectionalElapsedDwell&) = delete;
        DirectionalElapsedDwell& operator=(
            const DirectionalElapsedDwell&) = delete;
        DirectionalElapsedDwell(DirectionalElapsedDwell&&) = delete;
        DirectionalElapsedDwell& operator=(
            DirectionalElapsedDwell&&) = delete;

        [[nodiscard]] bool observe_qualifying_sample(
                std::chrono::steady_clock::time_point captured_at,
                std::chrono::steady_clock::duration required_duration,
                float direction_x,
                float direction_y) noexcept {
            const auto axis_sign = [](float value) {
                return value < 0.0f ? -1 : value > 0.0f ? 1 : 0;
            };
            const int direction_sign_x = axis_sign(direction_x);
            const int direction_sign_y = axis_sign(direction_y);
            constexpr int kAxisX = 1;
            constexpr int kAxisY = 2;
            const int current_axes =
                (direction_sign_x != 0 ? kAxisX : 0) |
                (direction_sign_y != 0 ? kAxisY : 0);
            if (current_axes == 0) {
                reset();
                return false;
            }

            int continuing_axes = 0;
            if ((witness_axes_ & kAxisX) != 0 &&
                direction_sign_x == witness_direction_x_) {
                continuing_axes |= kAxisX;
            }
            if ((witness_axes_ & kAxisY) != 0 &&
                direction_sign_y == witness_direction_y_) {
                continuing_axes |= kAxisY;
            }
            if (witness_axes_ == 0 || continuing_axes == 0) {
                dwell_.reset();
                witness_axes_ = current_axes;
                witness_direction_x_ = direction_sign_x;
                witness_direction_y_ = direction_sign_y;
            } else {
                // 候选轴只能随样本求交，不能通过 XY 桥接从 X 重选为 Y。
                // 因此整段驻留始终由至少一个从起点持续存在且同号的轴见证。
                witness_axes_ = continuing_axes;
            }
            return dwell_.observe_qualifying_sample(
                captured_at, required_duration);
        }

        void reset() noexcept {
            dwell_.reset();
            witness_axes_ = 0;
            witness_direction_x_ = 0;
            witness_direction_y_ = 0;
        }

    private:
        ElapsedDwell dwell_;
        int witness_axes_ = 0;
        int witness_direction_x_ = 0;
        int witness_direction_y_ = 0;
    };

    struct PredictionLeadTimingState final {
        PredictionLeadTimingState() noexcept = default;
        PredictionLeadTimingState(
            const PredictionLeadTimingState&) = delete;
        PredictionLeadTimingState& operator=(
            const PredictionLeadTimingState&) = delete;
        PredictionLeadTimingState(PredictionLeadTimingState&&) = delete;
        PredictionLeadTimingState& operator=(
            PredictionLeadTimingState&&) = delete;

        DirectionalElapsedDwell delay_candidate;
        ElapsedDwell no_delay_centered;
        DirectionalElapsedDwell no_delay_candidate;

        void reset_no_delay() noexcept {
            no_delay_centered.reset();
            no_delay_candidate.reset();
        }

        void reset() noexcept {
            delay_candidate.reset();
            reset_no_delay();
        }
    };

    AimConfig config;
    std::vector<Track> tracks;
    std::uint64_t next_track_id = 1;
    std::uint64_t last_sequence = 0;
    std::chrono::steady_clock::time_point last_captured_at{};
    std::chrono::steady_clock::time_point last_control_at{};
    std::uint64_t selected_track_id = 0;
    std::uint64_t leading_track_id = 0;
    int leading_frames = 0;
    int switch_cooldown = 0;
    float prediction_axis_measurement_x = 0.0f;
    float prediction_y_feedforward = 0.0f;
    float prediction_y_measurement = 0.0f;
    bool frame_prediction_enabled = false;
    bool prediction_source_gap_preserved = false;
    std::chrono::steady_clock::time_point prediction_last_valid_source_at{};
    std::uint64_t prediction_policy_track_id = 0;
    std::uint64_t prediction_policy_epoch = 0;
    std::uint64_t controller_track_id = 0;
    float filtered_x = 0.0f;
    // 进入 PI 请求的积分份额，经历与总请求相同的缩放和滤波。
    // 它不等于 anti-windup 回写后的积分状态，也不作为新的运动估计。
    float tracking_filtered_integral_x = 0.0f;
    // 比例纠偏的滤波份额仅用于移除旧位置记忆，不承担积分或相位状态。
    float tracking_filtered_proportional_x = 0.0f;
    float filtered_y = 0.0f;
    float shaped_x = 0.0f;
    float shaped_y = 0.0f;
    float residual_x = 0.0f;
    // 量化连续请求的生命周期方向，不参与速度判断或浮点控制。
    int quantization_request_direction_x = 0;
    float residual_y = 0.0f;
    bool recoil_y_owned = false;
    struct ModelResidualX {
        bool active=false;
        bool background_active=false;
        float previous_source_p=0.0f;
        // 有符号反馈积分保存已积累的 counts；仅本次增量使用真实 dt。
        float counts=0.0f;
        float float_total_rate=0.0f;
        float float_nominal_rate=0.0f;
        float float_position_counts=0.0f;
    } model_residual_x;
    float feedforward_x = 0.0f;
    float legacy_background_rate_x = 0.0f;
    float legacy_feedforward_interval_x = 0.0f;
    bool legacy_background_rate_active_x = false;
    float feedforward_y = 0.0f;
    float tracking_previous_error_x = 0.0f;
    float tracking_previous_control_center_x = 0.0f;
    float tracking_error_derivative_x = 0.0f;
    bool tracking_error_derivative_initialized = false;
    float tracking_target_velocity_counts_per_second_x = 0.0f;
    float tracking_previous_velocity_measurement_x = 0.0f;
    bool tracking_previous_velocity_measurement_valid_x = false;
    std::chrono::steady_clock::time_point tracking_velocity_measurement_source_at_x{};
    std::uint64_t tracking_velocity_measurement_epoch_x = 0;
    float tracking_velocity_measurement_scale_x = 0.0f;
    bool tracking_velocity_measurement_background_x = false;
    bool tracking_world_motion_observed_x = false;
    float world_motion_measurement_x = 0.0f;
    float world_motion_measurement_y = 0.0f;
    // 独立 prediction 状态使用 counts/second；基础控制器前馈仍保持
    // counts/frame，二者不能混用，否则瞬时帧间隔会改变预测距离。
    float prediction_world_velocity_x = 0.0f;
    float prediction_world_velocity_y = 0.0f;
    // 符号表示候选世界方向，绝对值表示同向有效测量累计时长（秒）。
    AxisMotionEvidence prediction_world_interval_evidence{};
    float prediction_world_interval_position = 0.0f;
    float prediction_world_interval_velocity = 0.0f;
    float prediction_motion_candidate_x_seconds = 0.0f;
    float prediction_motion_candidate_y_seconds = 0.0f;
    int prediction_candidate_low_motion_x_frames = 0;
    int prediction_candidate_low_motion_y_frames = 0;
    bool prediction_external_motion_evidence_x = false;
    bool prediction_external_motion_evidence_y = false;
    bool prediction_forecast_applied = false;
    float prediction_offset_x = 0.0f;
    float prediction_offset_y = 0.0f;
    float prediction_control_offset_x = 0.0f;
    float prediction_control_offset_y = 0.0f;
    float prediction_pending_projection_x = 0.0f;
    int prediction_opposite_public_brake_x_frames = 0;
    int prediction_low_motion_x_frames = 0;
    int prediction_low_motion_y_frames = 0;
    std::array<IssuedCommand, kControllerCommandHistoryCapacity>
        issued_commands{};
    std::size_t issued_command_next = 0;
    std::size_t issued_command_count = 0;
    ZeroAnchorHistoryCoverage zero_anchor_history{};
    float previous_command_x = 0.0f;
    float previous_command_y = 0.0f;
    std::chrono::steady_clock::time_point controller_at{};
    bool controller_initialized = false;
    bool controller_lock_active = false;
    bool controller_has_history = false;
    // 持锁身份独立于PI生命周期；无目标会清PI，但不能把重获冒充冷启动。
    std::uint64_t held_control_track_id = 0;
    std::uint64_t held_control_epoch = 0;
    float target_transition_seconds = kTargetTransitionSeconds;
    bool activation_frame_seen = false;
    bool previous_frame_locked = false;
    bool target_transition_gap = false;
    std::chrono::steady_clock::time_point target_transition_at{};
    struct VerticalTakeover {
        float elapsed = kTargetTransitionSeconds;
        float duration = kTargetTransitionSeconds;
        bool pending = false;
        bool gap = false;
        std::chrono::steady_clock::time_point at{};
    } vertical_takeover;
    bool shaper_initialized = false;
    std::uint64_t lead_track_id = 0;
    bool lead_active = false;
    bool lead_axis_active_x = false;
    bool lead_axis_active_y = false;
    bool lead_ever_activated = false;
    bool lead_rearm_ready = true;
    bool prediction_pullback_hold_x = false;
    bool prediction_pullback_hold_y = false;
    float prediction_pullback_direction_x = 0.0f;
    float prediction_pullback_direction_y = 0.0f;
    float prediction_pullback_hold_time_x = 0.0f;
    float prediction_pullback_hold_time_y = 0.0f;
    PredictionLeadTimingState lead_timing;
    float lead_direction_x = 0.0f;
    float lead_direction_y = 0.0f;
    float delay_lead_scale = 0.0f;
    float acquisition_range_radius = 0.0f;
    float active_range_radius = 0.0f;
    bool range_locked = false;
    bool range_allows_control = false;
    AimStatus logged_status = AimStatus::NOT_RUN;

    void log_status_transition(AimStatus status,
                               std::uint64_t sequence,
                               const char* reason) noexcept {
        if (status == logged_status) return;
        const AimStatus previous = logged_status;
        logged_status = status;
        switch (status) {
            case AimStatus::SUCCESS:
                LOG_INFO("aim", "Aim 状态变化: {} -> {}, seq={}, reason={}",
                         AimStatusName(previous), AimStatusName(status),
                         sequence, reason);
                break;
            case AimStatus::INVALID_INPUT:
                LOG_WARN("aim", "Aim 状态变化: {} -> {}, seq={}, reason={}",
                         AimStatusName(previous), AimStatusName(status),
                         sequence, reason);
                break;
            case AimStatus::TRACKING_FAILED:
            case AimStatus::CONTROL_FAILED:
                LOG_ERROR("aim", "Aim 状态变化: {} -> {}, seq={}, reason={}",
                          AimStatusName(previous), AimStatusName(status),
                          sequence, reason);
                break;
            case AimStatus::NOT_RUN:
                LOG_INFO("aim", "Aim 状态变化: {} -> {}, seq={}, reason={}",
                         AimStatusName(previous), AimStatusName(status),
                         sequence, reason);
                break;
        }
    }

    bool valid_config() const noexcept {
        return aim::detail::valid_aim_config(config);
    }

    bool valid_frame_order(
            const AimFrame& frame,
            std::chrono::steady_clock::time_point control_at) const noexcept {
        return last_sequence == 0 ||
            (frame.sequence > last_sequence &&
             frame.captured_at > last_captured_at &&
             control_at > last_control_at);
    }

    struct LeadProjection {
        float base_x = 0.0f;
        float base_y = 0.0f;
        float delay_compensated_x = 0.0f;
        float delay_compensated_y = 0.0f;
        float delay_x = 0.0f;
        float delay_y = 0.0f;
        float delay_seconds_x = 0.0f;
        float delay_seconds_y = 0.0f;
        float modelled_response_x_counts = 0.0f;
        float final_x = 0.0f;
        float final_y = 0.0f;
        float observation_age_seconds = 0.0f;
        bool delay_active = false;
        bool active = false;
    };

    void commit_frame_order(
            const AimFrame& frame,
            std::chrono::steady_clock::time_point control_at) noexcept {
        last_sequence = frame.sequence;
        last_captured_at = frame.captured_at;
        last_control_at = control_at;
    }

    std::vector<Observation> build_observations(
            const AimFrame& frame) const {
        std::vector<const Detection*> bodies;
        std::vector<const Detection*> heads;
        for (const auto& detection : frame.detections) {
            if (!finite_box(detection) ||
                detection.confidence < config.low_confidence) {
                continue;
            }
            if (contains_class(config.head_class_ids, detection.class_id)) {
                heads.push_back(&detection);
            } else if (config.person_class_ids.empty() ||
                       contains_class(config.person_class_ids,
                                      detection.class_id)) {
                bodies.push_back(&detection);
            }
        }

        const auto detection_order = [](const Detection* left,
                                        const Detection* right) {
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
            bodies.size(), std::vector<float>(heads.size(),
                                              kInvalidAssignmentCost));
        for (std::size_t body_index = 0;
             body_index < bodies.size(); ++body_index) {
            const Detection& body = *bodies[body_index];
            const float body_width = body.x2 - body.x1;
            const float body_height = body.y2 - body.y1;
            const float body_area = body_width * body_height;
            const float expected_x = (body.x1 + body.x2) * 0.5f;
            const float expected_y = body.y1 + body_height * 0.20f;
            for (std::size_t head_index = 0;
                 head_index < heads.size(); ++head_index) {
                const Detection& head = *heads[head_index];
                const float head_x = (head.x1 + head.x2) * 0.5f;
                const float head_y = (head.y1 + head.y2) * 0.5f;
                const float head_area = (head.x2 - head.x1) *
                                        (head.y2 - head.y1);
                const float area_ratio = body_area > 0.0f
                    ? head_area / body_area : 1.0f;
                if (head_x < body.x1 || head_x > body.x2 ||
                    head_y < body.y1 ||
                    head_y > body.y1 + body_height * 0.65f ||
                    area_ratio < 0.01f || area_ratio > 0.40f) {
                    continue;
                }
                head_costs[body_index][head_index] = center_distance(
                    head_x, head_y, expected_x, expected_y) /
                    std::max(1.0f, std::hypot(body_width, body_height));
            }
        }
        const std::vector<int> head_assignment =
            minimum_cost_assignment(head_costs);

        std::vector<Observation> observations;
        observations.reserve(bodies.size() + heads.size());
        std::vector<bool> head_used(heads.size(), false);
        for (std::size_t body_index = 0;
             body_index < bodies.size(); ++body_index) {
            const Detection* body = bodies[body_index];
            Observation observation;
            observation.x1 = body->x1;
            observation.y1 = body->y1;
            observation.x2 = body->x2;
            observation.y2 = body->y2;
            observation.confidence = body->confidence;
            observation.aim_ratio_x = 0.5f;
            observation.aim_ratio_y = config.body_aim_height_ratio;
            if (body_index < head_assignment.size() &&
                head_assignment[body_index] >= 0) {
                const std::size_t head_index = static_cast<std::size_t>(
                    head_assignment[body_index]);
                const Detection& head = *heads[head_index];
                head_used[head_index] = true;
                // 头框只参与头身归一化关联，不直接把头中心作为瞄点；基础瞄点的
                // 高度和横向有效范围统一由 AimConfig 控制，避免不同检测框尺度造成跳变。
                // 在 BODY 模式下，若配置的身体瞄点比例（或蹲姿/半遮挡比例）落入关联头框内部，
                // 将其温和下移至头框下缘以下（上限 0.42 胸上部），防止 BODY 模式把准星拉进头框。
                observation.aim_ratio_x = 0.5f;
                observation.aim_ratio_y = config.body_aim_height_ratio;
                observation.confidence =
                    std::max(observation.confidence, head.confidence);
                observation.aim_from_head = true;
                if (frame.preferred_part == AimFrame::PreferredPart::HEAD) {
                    // 手枪等头部偏好：把关联到的头中心换算回身体框比例，
                    // 保持既有轨迹/选择器使用同一身体坐标系。
                    const float body_width = body->x2 - body->x1;
                    const float body_height = body->y2 - body->y1;
                    const float head_x = (head.x1 + head.x2) * 0.5f;
                    const float head_y = (head.y1 + head.y2) * 0.5f;
                    observation.aim_ratio_x = std::clamp(
                        (head_x - body->x1) / std::max(1.0f, body_width),
                        0.0f, 1.0f);
                    observation.aim_ratio_y = std::clamp(
                        (head_y - body->y1) / std::max(1.0f, body_height),
                        0.0f, 1.0f);
                    observation.head_aim = true;
                } else {
                    const float body_height = body->y2 - body->y1;
                    const float head_bottom_ratio = std::clamp(
                        (head.y2 - body->y1) / std::max(1.0f, body_height),
                        0.0f, 1.0f);
                    constexpr float kBodyBelowHeadMargin = 0.04f;
                    constexpr float kBodyBelowHeadMaxRatio = 0.42f;
                    const float min_body_ratio = std::min(
                        kBodyBelowHeadMaxRatio,
                        head_bottom_ratio + kBodyBelowHeadMargin);
                    if (observation.aim_ratio_y < min_body_ratio) {
                        observation.aim_ratio_y = min_body_ratio;
                    }
                }
            }
            const auto [aim_x, aim_y] = point_from_ratio(
                observation.x1, observation.y1,
                observation.x2, observation.y2,
                observation.aim_ratio_x, observation.aim_ratio_y);
            observation.aim_x = aim_x;
            observation.aim_y = aim_y;
            observations.push_back(observation);
        }

        // 没有身体框时，头部观测可以延续既有轨迹；未匹配的低置信度头部
        // 不会创建确认轨迹，避免同一人物在头身框之间产生两个稳定 ID。
        for (std::size_t index = 0; index < heads.size(); ++index) {
            if (head_used[index]) continue;
            const Detection& head = *heads[index];
            Observation observation;
            observation.x1 = head.x1;
            observation.y1 = head.y1;
            observation.x2 = head.x2;
            observation.y2 = head.y2;
            observation.aim_ratio_x = 0.5f;
            observation.aim_ratio_y = config.body_aim_height_ratio;
            if (frame.preferred_part == AimFrame::PreferredPart::HEAD) {
                observation.aim_ratio_y = 0.5f;
                observation.head_aim = true;
            }
            observation.aim_x = head.x1 + (head.x2 - head.x1) *
                observation.aim_ratio_x;
            observation.aim_y = head.y1 + (head.y2 - head.y1) *
                observation.aim_ratio_y;
            observation.confidence = head.confidence;
            observation.head_only = true;
            observation.aim_from_head = true;
            observations.push_back(observation);
        }
        return observations;
    }

    void predict_tracks(std::chrono::steady_clock::time_point now,
                        float diagonal) noexcept {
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

    void update_matched_track(Track& track,
                              const Observation& observation,
                              float diagonal,
                              float roi_width, const AimFrame& frame) noexcept {
        const bool high = observation.confidence >= config.high_confidence;
        const float alpha = high
            ? kTrackPositionAlphaHigh : kTrackPositionAlphaLow;
        const float beta = high
            ? kTrackVelocityBetaHigh : kTrackVelocityBetaLow;
        // `track.head_only` 表示当前身份框采用的坐标语义。body 轨迹短时
        // 只剩 head 时会故意保持 false，以保留身体尺度；因此真正的原始
        // 观测语义切换必须比较相邻观测，不能把每个连续 head 帧都当成
        // body→head 并反复把 vx 减半。
        const bool box_semantics_changed =
            track.horizontal_observation_initialized
            ? track.last_observation_head_only != observation.head_only
            : track.head_only != observation.head_only;
        const float track_center_x = (track.x1 + track.x2) * 0.5f;
        const float track_center_y = (track.y1 + track.y2) * 0.5f;
        const float observation_center_x =
            (observation.x1 + observation.x2) * 0.5f;
        const float observation_center_x_ratio =
            observation_center_x / roi_width;
        const float roi_height = std::sqrt(std::max(
            1.0f, diagonal * diagonal - roi_width * roi_width));
        // 单侧裁切会改变“可见框中心”的坐标语义，却不会改变人物的物理
        // 中心。趋势窗口统一消费由稳定边和裁切前宽度重建的中心；普通框
        // 下它与原始中心完全相同，不增加候选、驻留或放行状态。
        float horizontal_trend_observation_center_x_ratio =
            observation_center_x_ratio;
        float current_body_reference_x1 = 0.0f;
        float current_body_reference_width = 0.0f;
        const float observation_center_y =
            (observation.y1 + observation.y2) * 0.5f;
        const float observation_center_y_ratio =
            observation_center_y / roi_height;
        const float previous_horizontal_reference_x =
            track.horizontal_reference_x - track.predicted_motion_x;
        const float center_motion_residual_x =
            observation_center_x - track_center_x;
        const float center_motion_residual_y =
            observation_center_y - track_center_y;
        float stable_motion_residual_x = center_motion_residual_x;
        float stable_motion_residual_y = center_motion_residual_y;
        float vertical_translation_consistency = 1.0f;
        float robust_horizontal_velocity_x = track.vx;
        float robust_horizontal_translation_consistency = 0.0f;
        float robust_horizontal_trend_center_x_ratio =
            observation_center_x_ratio;
        bool robust_horizontal_velocity_valid = false;
        bool robust_horizontal_trend_center_valid = false;
        float horizontal_prediction_correction_x = 0.0f;
        float horizontal_prediction_unsupported_blend = 0.0f;
        float horizontal_trend_unsupported_blend = 0.0f;
        bool horizontal_reversal_prediction_corrected = false;
        float horizontal_box_motion_residual_x = center_motion_residual_x;
        float velocity_beta_x = beta;
        float velocity_beta_y = beta;
        bool preserve_horizontal_box = false;
        bool isolate_horizontal_center_observation = false;
        bool isolate_fast_velocity_x =
            track.horizontal_velocity_isolation_frames > 0;
        bool isolate_horizontal_trend_observation =
            track.horizontal_trend_observation_isolation_frames > 0;
        bool horizontal_maneuver_active =
            track.horizontal_maneuver_frames > 0;
        bool suppress_center_velocity_x =
            track.horizontal_trend_rebuilding_from_partial;
        if (track.horizontal_velocity_isolation_frames > 0) {
            --track.horizontal_velocity_isolation_frames;
        }
        if (track.horizontal_trend_observation_isolation_frames > 0) {
            --track.horizontal_trend_observation_isolation_frames;
        }
        if (track.horizontal_maneuver_frames > 0) {
            --track.horizontal_maneuver_frames;
        } else {
            track.horizontal_maneuver_direction = 0.0f;
        }
        bool horizontal_trend_active = false;
        HorizontalTrendEstimate horizontal_trend;
        track.horizontal_translation_evidence_x = 0.0f;
        track.horizontal_control_translation_evidence_x = 0.0f;
        track.horizontal_raw_left_motion_x = 0.0f;
        track.horizontal_raw_right_motion_x = 0.0f;

        track.raw_observation_pair_valid = false;
        track.raw_previous_sequence = track.last_observation_sequence;
        track.raw_previous_epoch = track.last_observation_epoch;
        track.raw_previous_at = track.last_observation_at;

        // 趋势窗口只接收连续的身体框中心。原始 head 框是否出现不会改变
        // 身体坐标系；真正切到 head-only 或轨迹丢帧才重建窗口，避免把两种
        // 框尺度的切换写成水平运动。
        if (observation.head_only || box_semantics_changed) {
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
            reset_horizontal_trend(track);
            reset_horizontal_direction_history(track);
        }
        if (!observation.head_only && box_semantics_changed) {
            append_horizontal_trend(
                track, track.state_at, observation_center_x_ratio);
        }

        if (track.horizontal_observation_initialized &&
            track.last_observation_head_only != observation.head_only) {
            reset_horizontal_raw_motion(track);
        }
        if (track.horizontal_observation_initialized &&
            track.last_observation_head_only == observation.head_only) {
            track.raw_observation_pair_valid = true;
            // 世界运动观察器读取相邻原始框的两边共同位移，而不是已被 vx
            // 预测抵消后的残差。这里显式使用“上一原始观测”的语义，不能
            // 使用保留身体坐标系的 track.head_only：连续只剩 head 框时，
            // 后者会始终保持 false，但第二个 head 观测起仍应提供平移证据。
            const float raw_x1_motion =
                observation.x1 - track.last_observation_x1;
            const float raw_x2_motion =
                observation.x2 - track.last_observation_x2;
            track.horizontal_raw_left_motion_x = raw_x1_motion;
            track.horizontal_raw_right_motion_x = raw_x2_motion;
            const float raw_common_motion =
                common_edge_motion(raw_x1_motion, raw_x2_motion);
            const float raw_shape_motion =
                std::fabs(raw_x2_motion - raw_x1_motion);
            const float raw_evidence =
                std::fabs(raw_common_motion) + raw_shape_motion;
            const float raw_translation_consistency = raw_evidence > 0.0f
                ? std::fabs(raw_common_motion) / raw_evidence : 0.0f;
            track.horizontal_translation_evidence_x =
                raw_common_motion == 0.0f ? 0.0f : std::copysign(
                    raw_translation_consistency, raw_common_motion);
            track.horizontal_control_translation_evidence_x =
                track.horizontal_translation_evidence_x;
            const double raw_delta_seconds =
                std::chrono::duration<double>(
                    track.state_at - track.last_observation_at).count();
            if (raw_delta_seconds > 0.0) {
                append_horizontal_raw_motion(
                    track,
                    raw_common_motion /
                        clamp_delta_seconds(raw_delta_seconds));
                if (track.horizontal_raw_motion.count >=
                    kTrackHorizontalRawMotionSampleCount) {
                    robust_horizontal_velocity_x =
                        median_horizontal_raw_velocity_x(track);
                    robust_horizontal_velocity_valid = true;
                    const float raw_delta =
                        clamp_delta_seconds(raw_delta_seconds);
                    const float robust_common_motion =
                        robust_horizontal_velocity_x * raw_delta;
                    const float robust_translation_evidence =
                        std::fabs(robust_common_motion) + raw_shape_motion;
                    robust_horizontal_translation_consistency =
                        robust_translation_evidence > 0.0f
                            ? std::fabs(robust_common_motion) /
                                  robust_translation_evidence
                            : 0.0f;
                    if (raw_common_motion * robust_horizontal_velocity_x >
                        0.0f) {
                        // 当前原始共同边提供新鲜方向，三观测中值只补回因
                        // 单帧轮廓幅值噪声损失的一致性。两者不同向、当前
                        // 静止或语义重建均不借用历史，连续驻留语义不变。
                        track.horizontal_control_translation_evidence_x =
                            std::copysign(
                                std::max(
                                    raw_translation_consistency,
                                    robust_horizontal_translation_consistency),
                                raw_common_motion);
                    }
                    const float previous_raw_center_x =
                        (track.last_observation_x1 +
                         track.last_observation_x2) * 0.5f;
                    const float raw_center_motion =
                        observation_center_x - previous_raw_center_x;
                    const float non_common_center_motion =
                        raw_center_motion - raw_common_motion;
                    float previous_trend_center_x_ratio = 0.0f;
                    if (!latest_horizontal_trend_center_x_ratio(
                            track, previous_trend_center_x_ratio)) {
                        previous_trend_center_x_ratio =
                            previous_raw_center_x / roi_width;
                    }
                    robust_horizontal_trend_center_x_ratio =
                        previous_trend_center_x_ratio +
                        (robust_common_motion +
                         non_common_center_motion) / roi_width;
                    robust_horizontal_trend_center_valid = true;
                    const float raw_motion_innovation_ratio =
                        std::fabs(
                            raw_common_motion - robust_common_motion) /
                        roi_width;
                    if (raw_motion_innovation_ratio >
                        kTrackHorizontalTrendChangePointMaximumRoiWidthRatio) {
                        // 中值只为把三个真实时间间隔的共同边测量对齐；门限
                        // 在换回本帧位移并除以 ROI 后判断，不比较 px/s。
                        isolate_horizontal_trend_observation = true;
                        track.horizontal_trend_observation_isolation_frames =
                            kTrackHorizontalTrendObservationIsolationFrames - 1;
                    }
                }
            }
        }

        if (!box_semantics_changed) {
            const float x1_residual = observation.x1 - track.x1;
            const float x2_residual = observation.x2 - track.x2;
            const float y1_residual = observation.y1 - track.y1;
            const float y2_residual = observation.y2 - track.y2;
            const bool x_edges_coherent = x1_residual * x2_residual > 0.0f;
            const bool y_edges_coherent = y1_residual * y2_residual > 0.0f;
            stable_motion_residual_x =
                common_edge_motion(x1_residual, x2_residual);
            horizontal_box_motion_residual_x = stable_motion_residual_x;
            stable_motion_residual_y =
                common_edge_motion(y1_residual, y2_residual);
            const float target_diagonal = std::max(
                1.0f,
                std::hypot(
                    (track.x2 - track.x1 + observation.x2 - observation.x1) *
                        0.5f,
                    (track.y2 - track.y1 + observation.y2 - observation.y1) *
                        0.5f));
            const float coherent_deformation_maximum =
                target_diagonal *
                kTrackCoherentDeformationMaximumTargetDiagonal;
            const float shape_change_minimum = std::max(
                kTrackCoherentDeformationMinimumShapeChangePixels,
                target_diagonal *
                    kTrackCoherentDeformationMinimumShapeChangeTargetDiagonal);
            const bool width_changed =
                std::fabs(x2_residual - x1_residual) > shape_change_minimum;
            const bool height_changed =
                std::fabs(y2_residual - y1_residual) > shape_change_minimum;
            const bool shape_changed = width_changed || height_changed;
            const bool pose_changed = width_changed && height_changed;
            const float horizontal_deformation_residual_x =
                isolate_horizontal_trend_observation &&
                        robust_horizontal_trend_center_valid
                    ? robust_horizontal_trend_center_x_ratio * roi_width -
                          track_center_x
                    : center_motion_residual_x;
            const auto update_deformation = [=](bool shape_evidence,
                                                float residual,
                                                bool edges_coherent,
                                                int& hold_frames) {
                const bool deformation =
                    shape_evidence && edges_coherent &&
                    std::fabs(residual) <= coherent_deformation_maximum;
                if (deformation) {
                    hold_frames = kTrackCoherentDeformationHoldFrames;
                } else if (hold_frames > 0) {
                    --hold_frames;
                }
            };
            // 分轴形变保护只能读取本轴尺度。旧实现把 width||height 同时
            // 喂给 X/Y，单纯高度轮廓噪声也会冻结 X 位置后验，而 vx 继续
            // 推进历史 reference，曾是实机 X 追边、回摆和反向停发的跨轴根因。
            update_deformation(width_changed,
                               horizontal_deformation_residual_x,
                               x_edges_coherent,
                               track.shape_deformation_x_frames);
            update_deformation(height_changed,
                               center_motion_residual_y,
                               y_edges_coherent,
                               track.shape_deformation_y_frames);
            const float maximum_x_edge_residual =
                std::max(std::fabs(x1_residual), std::fabs(x2_residual));
            const float minimum_x_edge_residual =
                std::min(std::fabs(x1_residual), std::fabs(x2_residual));
            const float track_width = track.x2 - track.x1;
            const float observation_width = observation.x2 - observation.x1;
            const bool partial_visibility_x =
                !observation.head_only && width_changed &&
                maximum_x_edge_residual > 0.0f &&
                observation_width <=
                    track_width * kTrackPartialVisibilityMaximumWidthRatio &&
                minimum_x_edge_residual / maximum_x_edge_residual <=
                    kTrackPartialVisibilityStableEdgeMaximumResidualRatio;
            const bool pose_center_trend_x =
                pose_changed && x_edges_coherent &&
                std::fabs(horizontal_deformation_residual_x) <=
                    coherent_deformation_maximum;
            // 原宽高共同形变继续使用中心趋势；另补“一边稳定、另一边
            // 内缩”的半身可见性证据。对称缩放和普通单轴动画保持旧路径。
            if (pose_center_trend_x || partial_visibility_x) {
                track.horizontal_center_trend_frames =
                    kTrackCoherentDeformationHoldFrames;
            } else if (track.horizontal_center_trend_frames > 0) {
                --track.horizontal_center_trend_frames;
            }
            if (partial_visibility_x) {
                track.horizontal_trend_observation_isolation_frames = 0;
                track.horizontal_maneuver_frames = 0;
                track.horizontal_maneuver_direction = 0.0f;
                horizontal_maneuver_active = false;
                // 残差较大的边就是疑似被裁掉的一侧。仅同一侧连续出现才
                // 累计；左右交替更像轮廓抖动，不能提前接受成新框。
                const float partial_side =
                    std::fabs(x1_residual) > std::fabs(x2_residual) ? -1.0f
                                                                    : 1.0f;
                const bool same_partial_side =
                    partial_side == track.partial_visibility_x_side;
                const int previous_partial_frames =
                    same_partial_side ? track.partial_visibility_x_frames : 0;
                if (same_partial_side) {
                    track.partial_visibility_x_frames =
                        std::min(track.partial_visibility_x_frames + 1,
                                 kTrackPartialVisibilityConfirmFrames);
                } else {
                    track.partial_visibility_x_side = partial_side;
                    track.partial_visibility_x_frames = 1;
                    track.partial_visibility_x_reference_width = track_width;
                }
                const float reference_width = std::max(
                    track.partial_visibility_x_reference_width,
                    observation_width);
                const float canonical_center_x = partial_side < 0.0f
                    ? observation.x2 - reference_width * 0.5f
                    : observation.x1 + reference_width * 0.5f;
                current_body_reference_x1 = partial_side < 0.0f
                    ? observation.x2 - reference_width : observation.x1;
                current_body_reference_width = reference_width;
                horizontal_trend_observation_center_x_ratio =
                    canonical_center_x / roi_width;
                preserve_horizontal_box = track.partial_visibility_x_frames <
                                          kTrackPartialVisibilityConfirmFrames;
                const bool confirmed_now =
                    previous_partial_frames ==
                        kTrackPartialVisibilityConfirmFrames - 1 &&
                    track.partial_visibility_x_frames ==
                        kTrackPartialVisibilityConfirmFrames;
                if (preserve_horizontal_box || confirmed_now) {
                    // 小目标单侧裁切的中心偏移可能不足 ROI 的 2%。几何证据
                    // 已成立时，前两点仍必须无条件与主 OLS 隔离；第三个同侧
                    // 点才确认新的可见构图，并按原时间戳重建趋势。
                    if (previous_partial_frames == 0) {
                        // 不能把此前由普通 ROI 创新留下的候选与单侧裁切
                        // 拼接；几何序列必须从自己的第一帧独立计数。
                        clear_horizontal_trend_change_point(track);
                    }
                    append_horizontal_trend_change_candidate(
                        track,
                        partial_side,
                        track.state_at,
                        horizontal_trend_observation_center_x_ratio);
                    isolate_horizontal_center_observation = true;
                    suppress_center_velocity_x = true;
                    isolate_fast_velocity_x = true;
                    track.horizontal_velocity_isolation_frames =
                        confirmed_now
                            ? kTrackHorizontalVelocityIsolationFrames
                            : kTrackHorizontalVelocityIsolationFrames;
                    if (confirmed_now) {
                        commit_horizontal_trend_change_point(track);
                        reset_horizontal_geometry_history(track);
                        // 第三帧只确认新的可见框语义；已有平移速度保持连续，
                        // 候选中心不能再通过清零制造延迟投影阶跃。
                        track.horizontal_trend_rebuilding_from_partial = true;
                        track.partial_visibility_x_recovery_pending = true;
                        track.accepted_partial_visibility_x_width =
                            observation_width;
                        track.accepted_partial_visibility_x_side =
                            partial_side;
                        suppress_center_velocity_x = true;
                    }
                }
            } else {
                const bool abandoned_partial_candidate =
                    track.partial_visibility_x_frames > 0 &&
                    track.partial_visibility_x_frames <
                        kTrackPartialVisibilityConfirmFrames;
                track.partial_visibility_x_frames = 0;
                track.partial_visibility_x_side = 0.0f;
                if (abandoned_partial_candidate) {
                    clear_horizontal_trend_change_point(track);
                    track.partial_visibility_x_reference_width = 0.0f;
                }
            }
            const bool accepted_partial_visibility_x =
                track.partial_visibility_x_recovery_pending &&
                track.accepted_partial_visibility_x_width > 0.0f &&
                track.partial_visibility_x_reference_width > 0.0f &&
                observation_width <=
                    track.accepted_partial_visibility_x_width * 1.10f;
            if (accepted_partial_visibility_x) {
                current_body_reference_width =
                    track.partial_visibility_x_reference_width;
                current_body_reference_x1 =
                    track.accepted_partial_visibility_x_side < 0.0f
                        ? observation.x2 - current_body_reference_width
                        : observation.x1;
                const float canonical_center_x =
                    track.accepted_partial_visibility_x_side < 0.0f
                        ? observation.x2 -
                            track.partial_visibility_x_reference_width * 0.5f
                        : observation.x1 +
                            track.partial_visibility_x_reference_width * 0.5f;
                horizontal_trend_observation_center_x_ratio =
                    canonical_center_x / roi_width;
            }
            const bool full_visibility_recovery_x =
                !observation.head_only &&
                track.partial_visibility_x_recovery_pending && width_changed &&
                track.accepted_partial_visibility_x_width > 0.0f &&
                maximum_x_edge_residual > 0.0f &&
                observation_width >=
                    track.accepted_partial_visibility_x_width /
                        kTrackPartialVisibilityMaximumWidthRatio &&
                minimum_x_edge_residual / maximum_x_edge_residual <=
                    kTrackPartialVisibilityStableEdgeMaximumResidualRatio;
            if (full_visibility_recovery_x) {
                current_body_reference_width = 0.0f;
                // 已接受的单侧半框恢复为完整框时，两种中心语义不能混进
                // 同一 OLS。以首个完整框重新播种；满五点前既不消费原始
                // 中心残差，也不把扩边误当成人物速度。
                reset_horizontal_trend(track);
                reset_horizontal_geometry_history(track);
                track.partial_visibility_x_recovery_pending = false;
                track.accepted_partial_visibility_x_width = 0.0f;
                track.accepted_partial_visibility_x_side = 0.0f;
                track.partial_visibility_x_reference_width = 0.0f;
                append_horizontal_trend(
                    track, track.state_at, observation_center_x_ratio);
                track.horizontal_trend_rebuilding_from_partial = true;
                track.horizontal_center_trend_frames =
                    kTrackCoherentDeformationHoldFrames;
                isolate_horizontal_center_observation = true;
                suppress_center_velocity_x = true;
                isolate_fast_velocity_x = true;
                track.horizontal_velocity_isolation_frames =
                    kTrackHorizontalVelocityIsolationFrames;
                track.horizontal_trend_observation_isolation_frames = 0;
                track.horizontal_maneuver_frames = 0;
                track.horizontal_maneuver_direction = 0.0f;
                horizontal_maneuver_active = false;
            }
            if (!observation.head_only) {
                float direction_center_y_ratio = observation_center_y_ratio;
                if (track.horizontal_direction.count != 0) {
                    const std::size_t newest =
                        (track.horizontal_direction.next +
                         kTrackHorizontalTrendSampleCount - 1) %
                        kTrackHorizontalTrendSampleCount;
                    const float previous_direction_center_y_ratio =
                        track.horizontal_direction.center_y_ratio[newest];
                    const float vertical_common_motion = std::fabs(
                        common_edge_motion(y1_residual, y2_residual));
                    const float vertical_shape_motion =
                        std::fabs(y2_residual - y1_residual);
                    const float vertical_motion_total =
                        vertical_common_motion + vertical_shape_motion;
                    const float vertical_path_translation_consistency =
                        vertical_motion_total > 0.0f
                            ? vertical_common_motion /
                                  vertical_motion_total
                            : 0.0f;
                    direction_center_y_ratio =
                        previous_direction_center_y_ratio +
                        (direction_center_y_ratio -
                         previous_direction_center_y_ratio) *
                            vertical_path_translation_consistency *
                            vertical_path_translation_consistency;
                }
                append_horizontal_direction_history(
                    track, track.state_at,
                    horizontal_trend_observation_center_x_ratio,
                    direction_center_y_ratio, observation_center_y_ratio);
            }
            update_deformation(pose_changed,
                               center_motion_residual_y,
                               y_edges_coherent,
                               track.pose_deformation_y_frames);
            const float raw_translation_consistency =
                std::fabs(track.horizontal_translation_evidence_x);
            const float raw_motion_side =
                raw_translation_consistency <
                        kHorizontalTranslationEvidenceConsistencyMinimum
                    ? 0.0f
                    : std::copysign(
                          1.0f, track.horizontal_translation_evidence_x);
            const auto stage_horizontal_change_point =
                [&](float outside_side) {
                    // 候选前两帧继续使用不含异常点的主趋势。首次机动同时
                    // 隔离位置和速度；已确认机动已有三帧中值速度，可继续
                    // 消费鲁棒测量，只隔离候选位置，避免“保护”本身制造滞后。
                    suppress_center_velocity_x = true;
                    const bool isolate_candidate_velocity =
                        !horizontal_maneuver_active ||
                        !robust_horizontal_velocity_valid;
                    isolate_fast_velocity_x = isolate_candidate_velocity;
                    track.horizontal_velocity_isolation_frames =
                        isolate_candidate_velocity
                            ? kTrackHorizontalVelocityIsolationFrames : 0;
                    // 未确认候选不能把 raw 中心写入主窗，也不能让 240 Hz
                    // 时间轴缺样。用三帧中值共同位移积分出的替代中心占位；
                    // 若第三点确认真实新段，commit 会原子丢弃这些旧窗占位
                    // 并以候选原时间戳重建。
                    if (robust_horizontal_trend_center_valid) {
                        append_horizontal_trend(
                            track,
                            track.state_at,
                            robust_horizontal_trend_center_x_ratio);
                        horizontal_trend = estimate_horizontal_trend(
                            track, track.state_at);
                    }
                    append_horizontal_trend_change_candidate(
                        track,
                        outside_side,
                        track.state_at,
                        horizontal_trend_observation_center_x_ratio);
                    if (track.horizontal_trend_change.count <
                        kTrackHorizontalTrendChangePointConfirmSampleCount) {
                        return;
                    }
                    if (horizontal_maneuver_active) {
                        const HorizontalTrendChangePoint& active_change =
                            track.horizontal_trend_change;
                        const float directed_center_displacement_ratio =
                            (active_change.center_x_ratio[
                                 active_change.count - 1] -
                             active_change.center_x_ratio[0]) * outside_side;
                        if (outside_side ==
                                track.horizontal_maneuver_direction ||
                            directed_center_displacement_ratio <
                            kTrackHorizontalTrendChangePointMaximumRoiWidthRatio) {
                            // 快通道中的相机反馈与姿态三角波可能让相邻两边
                            // 连续同向，却只在 ROI 内往返很短距离。二次机动
                            // 必须同时反向并具备至少 2% ROI 的中心净位移；
                            // 同向加速本就属于当前机动，两类情况都不能重播种
                            // 速度。主 OLS 已逐帧接收鲁棒替代中心，无需再把
                            // 这三个 raw 候选重复写回或制造相同时间戳样本。
                            clear_horizontal_trend_change_point(track);
                            horizontal_trend = estimate_horizontal_trend(
                                track, track.state_at);
                            return;
                        }
                    }
                    const HorizontalTrendChangePoint confirmed_change =
                        track.horizontal_trend_change;
                    float confirmed_velocity_x =
                        robust_horizontal_velocity_valid
                            ? robust_horizontal_velocity_x : track.vx;
                    const double confirmed_duration =
                        std::chrono::duration<double>(
                            confirmed_change.captured_at[
                                confirmed_change.count - 1] -
                            confirmed_change.captured_at[0]).count();
                    if (!robust_horizontal_velocity_valid &&
                        confirmed_duration > 0.0) {
                        confirmed_velocity_x =
                            (confirmed_change.center_x_ratio[
                                 confirmed_change.count - 1] -
                             confirmed_change.center_x_ratio[0]) *
                            roi_width /
                            static_cast<float>(confirmed_duration);
                    }
                    commit_horizontal_trend_change_point(track);
                    horizontal_trend = {};
                    track.horizontal_maneuver_frames =
                        kTrackHorizontalManeuverFrames - 1;
                    track.horizontal_maneuver_direction = outside_side;
                    horizontal_maneuver_active = true;
                    track.horizontal_velocity_isolation_frames = 0;
                    // 当前确认帧只消费三点候选斜率的有界播种；从下一帧起
                    // 再开放 residual/dt 快通道，避免同一观测被重复计入。
                    const float raw_consistency_squared =
                        raw_translation_consistency *
                        raw_translation_consistency;
                    const float velocity_seed_gain =
                        kTrackHorizontalManeuverVelocitySeedGain *
                        raw_consistency_squared * raw_consistency_squared;
                    track.vx += (confirmed_velocity_x - track.vx) *
                                velocity_seed_gain;
                    isolate_fast_velocity_x = true;
                    suppress_center_velocity_x = false;
                };
            if (!observation.head_only) {
                if (isolate_horizontal_center_observation) {
                    // 候选未确认时继续按不含候选的主趋势推进；第三点提交后
                    // 新窗只有三个样本，会自然走下面的几何预热 fallback。
                    horizontal_trend =
                        estimate_horizontal_trend(track, track.state_at);
                } else if (horizontal_maneuver_active &&
                           track.horizontal_trend.count <
                               kTrackHorizontalTrendMinimumSampleCount) {
                    float candidate_side = 0.0f;
                    if (raw_motion_side != 0.0f) {
                        const float center_residual_ratio =
                            center_motion_residual_x / roi_width;
                        if (raw_motion_side !=
                                track.horizontal_maneuver_direction &&
                            std::fabs(center_residual_ratio) >
                                kTrackHorizontalTrendChangePointMaximumRoiWidthRatio &&
                            std::copysign(1.0f, center_residual_ratio) ==
                                raw_motion_side) {
                            candidate_side = raw_motion_side;
                        }
                    } else if (std::fabs(center_motion_residual_x) /
                                           roi_width >
                                       kTrackHorizontalTrendChangePointMaximumRoiWidthRatio) {
                        const float center_residual_side = std::copysign(
                            1.0f, center_motion_residual_x);
                        if (center_residual_side !=
                            track.horizontal_maneuver_direction) {
                            candidate_side = center_residual_side;
                        }
                    }
                    if (candidate_side != 0.0f) {
                        // 新段三点 OLS 尚未有效时，用相对预测中心的 ROI
                        // 空间创新补齐同一候选规则；仍不读取 px/s。
                        stage_horizontal_change_point(candidate_side);
                    } else {
                        clear_horizontal_trend_change_point(track);
                        append_horizontal_trend(
                            track, track.state_at,
                            isolate_horizontal_trend_observation &&
                                    robust_horizontal_trend_center_valid
                                ? robust_horizontal_trend_center_x_ratio
                                : horizontal_trend_observation_center_x_ratio);
                        horizontal_trend =
                            estimate_horizontal_trend(track, track.state_at);
                    }
                } else if ((horizontal_maneuver_active ||
                            track.horizontal_center_trend_frames > 0) &&
                           track.horizontal_trend.count >=
                               kTrackHorizontalTrendMinimumSampleCount) {
                    // 先用未包含当前观测的稳定窗口外推到当前采集时刻。
                    // 越界候选在确认前不进入主窗，避免单/双帧异常在恢复后
                    // 继续污染回归并形成延迟误重置。
                    horizontal_trend =
                        estimate_horizontal_trend(track, track.state_at);
                    if (horizontal_trend.valid) {
                        const float innovation =
                            horizontal_trend_observation_center_x_ratio -
                            horizontal_trend.position_ratio;
                        float outside_side = 0.0f;
                        if (innovation <
                            -kTrackHorizontalTrendChangePointMaximumRoiWidthRatio) {
                            outside_side = -1.0f;
                        } else if (
                            innovation >
                            kTrackHorizontalTrendChangePointMaximumRoiWidthRatio) {
                            outside_side = 1.0f;
                        }
                        if (horizontal_maneuver_active &&
                            track.horizontal_maneuver_direction != 0.0f) {
                            if (raw_motion_side != 0.0f) {
                                // 快通道内二次真实换向的当前位置可能仍落在旧
                                // 趋势同侧。相邻共同边只提供物理方向，仍须与
                                // 2% ROI 的趋势位置创新同侧才建立候选；否则
                                // 可能只是闭环相机反馈压过了本帧框宽变化。
                                outside_side =
                                    raw_motion_side !=
                                            track.horizontal_maneuver_direction &&
                                    outside_side == raw_motion_side
                                        ? raw_motion_side : 0.0f;
                            } else if (outside_side ==
                                       track.horizontal_maneuver_direction) {
                                outside_side = 0.0f;
                            }
                        }
                        if (outside_side != 0.0f) {
                            stage_horizontal_change_point(outside_side);
                        } else {
                            clear_horizontal_trend_change_point(track);
                            append_horizontal_trend(
                                track,
                                track.state_at,
                                isolate_horizontal_trend_observation &&
                                        robust_horizontal_trend_center_valid
                                    ? robust_horizontal_trend_center_x_ratio
                                    : horizontal_trend_observation_center_x_ratio);
                            horizontal_trend =
                                estimate_horizontal_trend(
                                    track, track.state_at);
                        }
                    } else {
                        clear_horizontal_trend_change_point(track);
                        append_horizontal_trend(
                            track, track.state_at,
                            isolate_horizontal_trend_observation &&
                                    robust_horizontal_trend_center_valid
                                ? robust_horizontal_trend_center_x_ratio
                                : horizontal_trend_observation_center_x_ratio);
                    }
                } else {
                    // OLS 尚未有效时只能继续预热；变点候选不能跨中心趋势
                    // 保护段或无效拟合累计。
                    clear_horizontal_trend_change_point(track);
                    append_horizontal_trend(
                        track, track.state_at,
                        isolate_horizontal_trend_observation &&
                                robust_horizontal_trend_center_valid
                            ? robust_horizontal_trend_center_x_ratio
                            : horizontal_trend_observation_center_x_ratio);
                    if (track.horizontal_center_trend_frames > 0) {
                        horizontal_trend =
                            estimate_horizontal_trend(track, track.state_at);
                    }
                }
            }
            const float horizontal_track_width = track.x2 - track.x1;
            const float horizontal_track_anchor_x = track.x1 +
                horizontal_track_width * track.aim_ratio_x;
            // 历史 reference 继续服务已验证的换向/普通 prediction 库存。
            // OLS 姿态段另看同帧观测框：predict_tracks() 会让旧框和 reference
            // 一起前移，只比较两者会漏掉当前观测拉回框后显出的趋势库存。
            const float horizontal_observation_anchor_x = observation.x1 +
                observation_width * track.aim_ratio_x;
            const float horizontal_half_range =
                config.body_aim_range_percent / 200.0f;
            const bool horizontal_old_prediction_inventory_visible =
                horizontal_track_width > 0.0f &&
                (track.horizontal_reference_x - horizontal_track_anchor_x) *
                    track.vx > 0.0f &&
                std::fabs(
                    track.horizontal_reference_x - horizontal_track_anchor_x) /
                        horizontal_track_width >=
                    horizontal_half_range *
                        kTrackHorizontalUnsupportedMotionMinimumAimRangeRatio;
            const bool horizontal_trend_prediction_inventory_same_side =
                track.horizontal_center_trend_frames > 0 &&
                observation_width > 0.0f &&
                (track.horizontal_reference_x -
                 horizontal_observation_anchor_x) * track.vx > 0.0f;
            const bool horizontal_trend_prediction_inventory_visible =
                horizontal_trend_prediction_inventory_same_side &&
                std::fabs(
                    track.horizontal_reference_x -
                    horizontal_observation_anchor_x) /
                        observation_width >=
                    horizontal_half_range *
                        kTrackHorizontalUnsupportedMotionMinimumAimRangeRatio;
            const bool horizontal_trend_prediction_inventory_unwinding =
                track.horizontal_center_trend_frames > 0 &&
                observation_width > 0.0f &&
                track.horizontal_prediction_unsupported_seconds > 0.0f;
            const bool horizontal_recent_raw_direction_confirmed =
                latest_two_horizontal_raw_motion_same_direction(
                    track, robust_horizontal_velocity_x);
            const bool horizontal_reversal_candidate_or_maneuver =
                horizontal_maneuver_active ||
                (!isolate_horizontal_center_observation &&
                 horizontal_recent_raw_direction_confirmed &&
                 (track.horizontal_trend_change.count > 0 ||
                  horizontal_old_prediction_inventory_visible));
            if (horizontal_reversal_candidate_or_maneuver &&
                robust_horizontal_velocity_valid &&
                robust_horizontal_velocity_x * track.vx < 0.0f &&
                std::fabs(
                    track.horizontal_control_translation_evidence_x) >=
                    kHorizontalTranslationEvidenceConsistencyMinimum) {
                // 三点共同边已经确认与旧 vx 反向，且 OLS 位置创新已进入
                // 独立候选/正式机动段，或旧方向 reference 库存已清晰可见。
                // 候选期不提前接纳中心；提交后继续同一差额直到 vx 过零，
                // 避免候选→机动交接反向折返一帧。
                const float consistency_squared =
                    robust_horizontal_translation_consistency *
                    robust_horizontal_translation_consistency;
                horizontal_prediction_correction_x =
                    (robust_horizontal_velocity_x * track.prediction_dt -
                     track.predicted_motion_x) *
                    consistency_squared;
                horizontal_reversal_prediction_corrected = true;
            }
            // 反向分支已用“新观测位移－旧预测位移”给出完整差额；低支持
            // 分支只处理停顿/减速，二者互斥以免重复撤销同一预测。
            if (!horizontal_reversal_prediction_corrected &&
                (horizontal_old_prediction_inventory_visible ||
                 horizontal_trend_prediction_inventory_visible ||
                 horizontal_trend_prediction_inventory_unwinding) &&
                !observation.head_only && !box_semantics_changed &&
                !isolate_horizontal_center_observation &&
                !track.horizontal_trend_rebuilding_from_partial) {
                const float unsupported_weight =
                    horizontal_prediction_unsupported_weight(
                        track,
                        horizontal_trend_prediction_inventory_unwinding &&
                                horizontal_trend.valid
                            ? horizontal_trend.velocity_ratio * roi_width
                            : track.vx);
                if (unsupported_weight > 0.0f) {
                    // 关闭延迟补偿后，该功能保存的参数不能继续改变基础轨迹
                    // 的释放时长；保留原观测步长，开启路径仍使用既有延迟。
                    const float ramp_seconds = std::max(
                        track.prediction_dt,
                        config.enable_delay_compensation
                            ? config.control_delay_ms / 1000.0f : 0.0f);
                    track.horizontal_prediction_unsupported_seconds =
                        std::min(
                            ramp_seconds,
                            track.horizontal_prediction_unsupported_seconds +
                                track.prediction_dt);
                    const float ramp =
                        track.horizontal_prediction_unsupported_seconds /
                        ramp_seconds;
                    horizontal_prediction_unsupported_blend =
                        unsupported_weight * ramp;
                    horizontal_trend_unsupported_blend =
                        (horizontal_trend_prediction_inventory_visible ||
                         horizontal_trend_prediction_inventory_unwinding)
                            ? horizontal_prediction_unsupported_blend
                            : 0.0f;
                    // 连续三次共同边都远小于旧预测时，渐入释放本帧旧 X
                    // 预测库存。该权重还会在下方把仍有效的 OLS 位置/速度
                    // 外推切回当前共同边；框、Y 和 OLS 历史本身不变，vx
                    // 仅经原速度锚连续收敛到新鲜共同边。观测重新支持趋势
                    // 后权重立即归零。
                    horizontal_prediction_correction_x -=
                        track.predicted_motion_x *
                        horizontal_prediction_unsupported_blend;
                } else {
                    track.horizontal_prediction_unsupported_seconds = 0.0f;
                }
            } else {
                track.horizontal_prediction_unsupported_seconds = 0.0f;
            }
            if (horizontal_maneuver_active &&
                robust_horizontal_velocity_valid) {
                // predict_tracks() 已先按旧 vx 推进控制点。三帧中值共同边
                // 速度给出本帧鲁棒位移，只校正“测量速度－预测速度”的
                // 差额；单/双帧中心跳变及其恢复脉冲不会直接移动 reference。
                stable_motion_residual_x =
                    (robust_horizontal_velocity_x - track.vx) *
                    track.prediction_dt;
                // 一致性只约束本帧共同边快通道。OLS 已由多帧可信中心构成，
                // 不能再让当前一帧的框形变置信度缩放完整趋势位置残差。
                const float consistency_squared =
                    robust_horizontal_translation_consistency *
                    robust_horizontal_translation_consistency;
                stable_motion_residual_x *=
                    consistency_squared * consistency_squared;
            }
            if (track.horizontal_center_trend_frames > 0) {
                if (horizontal_trend.valid) {
                    // 增长窗口相邻帧只增加一个样本，拟合端点仍经既有
                    // alpha 合入；不会在第 51 帧形成一步状态切换。
                    const float trend_position_residual_x =
                        horizontal_trend.position_ratio * roi_width -
                        track.horizontal_reference_x;
                    if (horizontal_maneuver_active) {
                        // 新窗第五点首次满足 OLS 有效条件，不能把快通道与
                        // OLS 端点的相位差一次写入历史 reference。仅在 5/6/7/8 点
                        // 按 1/4、1/2、3/4、1 连续交接；权重只由有效样本
                        // 数决定，不读取人物速度。
                        const float trend_blend = std::clamp(
                            static_cast<float>(
                                track.horizontal_trend.count -
                                kTrackHorizontalTrendMinimumSampleCount + 1) /
                                4.0f,
                            0.0f, 1.0f);
                        stable_motion_residual_x +=
                            (trend_position_residual_x -
                             stable_motion_residual_x) * trend_blend;
                    } else {
                        stable_motion_residual_x =
                            trend_position_residual_x;
                    }
                    if (!horizontal_maneuver_active &&
                        horizontal_trend_unsupported_blend > 0.0f) {
                        // predict_tracks() 已把旧 vx 同时写入身份框和 reference，
                        // 所以共同边残差是“当前观测位移－旧预测位移”。这里
                        // 补回同帧 predicted_motion_x，得到预测前坐标系下的新鲜
                        // 观测位移；再与上方等权撤销旧预测，避免重复反拉。
                        const float observed_motion_residual_x =
                            horizontal_box_motion_residual_x +
                            track.predicted_motion_x;
                        stable_motion_residual_x +=
                            (observed_motion_residual_x -
                             stable_motion_residual_x) *
                            horizontal_trend_unsupported_blend;
                    }
                    horizontal_trend_active = true;
                } else {
                    // 首四个观测尚不足以拟合斜率，沿用两侧共同位移；
                    // 该几何 fallback 不判断快慢，且只持续约 17 ms。
                    velocity_beta_x *=
                        kTrackDeformationVelocityBetaScaleMaximum;
                }
            } else if (track.shape_deformation_x_frames > 0) {
                stable_motion_residual_x = 0.0f;
                velocity_beta_x *= kTrackDeformationVelocityBetaScaleMaximum;
            }
            if (track.horizontal_trend_rebuilding_from_partial &&
                track.horizontal_trend.count >=
                    kTrackHorizontalTrendMinimumSampleCount) {
                track.horizontal_trend_rebuilding_from_partial = false;
            }
            // Y 与 X 使用同一种几何分解：两条边的共同位移是平移，边缘
            // 分歧是高度/姿态形变。旧路径用 |vy|>=8 px/s、18+4 帧状态机
            // 冻结后验，再让绝对 aim_y 撞击配置高度 ±5% 硬边界；真机中
            // 该边界占 31.38% 帧并发生 1781 次切换。这里改为无量纲连续
            // 一致性，不再按速度或驻留帧切换语义。
            const float vertical_common_motion = std::fabs(
                common_edge_motion(y1_residual, y2_residual));
            const float vertical_shape_motion =
                std::fabs(y2_residual - y1_residual);
            const float vertical_motion_total =
                vertical_common_motion + vertical_shape_motion;
            vertical_translation_consistency =
                vertical_motion_total > 0.0f
                    ? vertical_common_motion / vertical_motion_total
                    : 0.0f;
            if (track.shape_deformation_y_frames > 0) {
                const float translation_weight = y_edges_coherent
                    ? vertical_translation_consistency *
                          vertical_translation_consistency
                    : 0.0f;
                stable_motion_residual_y *= translation_weight;
                velocity_beta_y *=
                    kTrackDeformationVelocityBetaScaleMinimum +
                    (kTrackDeformationVelocityBetaScaleMaximum -
                     kTrackDeformationVelocityBetaScaleMinimum) *
                        translation_weight;
            }
            if (!x_edges_coherent) {
                velocity_beta_x *=
                    kTrackDeformationVelocityBetaScaleMaximum;
            }
            if (!y_edges_coherent) {
                velocity_beta_y *=
                    kTrackDeformationVelocityBetaScaleMaximum;
            }
        }
        // 身体框短时消失、只剩头框时保留既有身体尺度，只用头部观测平移状态。
        // 否则下一帧身体框恢复会制造一次无意义的尺度突变并破坏多目标关联。
        if (observation.head_only && !track.head_only) {
            stable_motion_residual_x =
                observation.aim_x - current_horizontal_aim_x(track);
            stable_motion_residual_y = observation.aim_y - track.aim_y;
            track.x1 += stable_motion_residual_x * alpha;
            track.x2 += stable_motion_residual_x * alpha;
            track.y1 += stable_motion_residual_y * alpha;
            track.y2 += stable_motion_residual_y * alpha;
        } else {
            if (preserve_horizontal_box) {
                // 单侧截断尚未确认时只消费两边都支持的平移，不把移动的
                // 可见边界写入身份框。持续第三帧会退出该分支并接受新框。
                const float dx = horizontal_box_motion_residual_x * alpha;
                track.x1 += dx;
                track.x2 += dx;
            } else {
                // 历史趋势的异常隔离不替代当前身份框位置；已匹配的框仍
                // 消费本帧观测，避免把真实共同跃迁变成额外滞后。
                track.x1 += (observation.x1 - track.x1) * alpha;
                track.x2 += (observation.x2 - track.x2) * alpha;
            }
            track.y1 += (observation.y1 - track.y1) * alpha;
            track.y2 += (observation.y2 - track.y2) * alpha;
            track.head_only = observation.head_only;
        }

        // 身体框是头身模型的稳定坐标系。头框出现时只平滑更新框内归一化
        // 瞄点；头框连续缺失期间保留既有比例，避免在头中心和身体默认点间跳变。
        if (!observation.head_only) {
            if (observation.head_aim) {
                const float ratio_alpha = track.head_aim
                    ? alpha : std::min(alpha, 0.25f);
                track.aim_ratio_x +=
                    (observation.aim_ratio_x - track.aim_ratio_x) * ratio_alpha;
                track.aim_ratio_y +=
                    (observation.aim_ratio_y - track.aim_ratio_y) * ratio_alpha;
                track.head_aim = true;
                track.aim_from_head = true;
            } else if (track.head_aim) {
                // 头框消失后回到身体默认比例；平滑回落，避免瞄点上下跳变。
                const float ratio_alpha = std::min(alpha, 0.25f);
                track.aim_ratio_x +=
                    (observation.aim_ratio_x - track.aim_ratio_x) * ratio_alpha;
                track.aim_ratio_y +=
                    (observation.aim_ratio_y - track.aim_ratio_y) * ratio_alpha;
                if (std::abs(track.aim_ratio_x - observation.aim_ratio_x) < 0.01f &&
                    std::abs(track.aim_ratio_y - observation.aim_ratio_y) < 0.01f) {
                    track.head_aim = false;
                }
                track.aim_from_head = false;
            } else if (observation.aim_from_head) {
                const float ratio_alpha = track.aim_from_head
                    ? alpha : std::min(alpha, 0.25f);
                track.aim_ratio_x +=
                    (observation.aim_ratio_x - track.aim_ratio_x) * ratio_alpha;
                track.aim_ratio_y +=
                    (observation.aim_ratio_y - track.aim_ratio_y) * ratio_alpha;
                track.aim_from_head = true;
            } else if (!track.aim_from_head) {
                track.aim_ratio_x = observation.aim_ratio_x;
                track.aim_ratio_y = observation.aim_ratio_y;
            }
        } else if (track.head_only) {
            track.aim_ratio_x = 0.5f;
            track.aim_ratio_y = 0.5f;
            track.aim_from_head = true;
            track.head_aim =
                frame.preferred_part == AimFrame::PreferredPart::HEAD;
        } else {
            const float observed_ratio_x = normalized_position(
                observation.aim_x, track.x1, track.x2);
            const float observed_ratio_y = normalized_position(
                observation.aim_y, track.y1, track.y2);
            const float ratio_alpha = std::min(alpha, 0.25f);
            track.aim_ratio_x +=
                (observed_ratio_x - track.aim_ratio_x) * ratio_alpha;
            track.aim_ratio_y +=
                (observed_ratio_y - track.aim_ratio_y) * ratio_alpha;
            track.aim_from_head = true;
        }
        const auto [observed_aim_x, observed_aim_y] = point_from_ratio(
            track.x1, track.y1, track.x2, track.y2,
            track.aim_ratio_x, track.aim_ratio_y);
        if (box_semantics_changed) {
            // 头框和身体框的坐标语义不同，切换时直接采用已归一化的新点，
            // 避免把合法尺度切换长期滞留在旧框内。
            track.horizontal_reference_x = observed_aim_x;
            track.aim_y = observed_aim_y;
        } else {
            // predict_tracks() 已按速度完成本帧推进。常规段的共同边缘位移
            // 使用与关联框相同的增益；X 宽高共同形变段则使用时间趋势端点。
            // 其余框内形变或缓慢尺度变化使用独立低增益。
            track.horizontal_reference_x += stable_motion_residual_x * alpha;
            track.horizontal_reference_x += horizontal_prediction_correction_x;
            track.aim_y += stable_motion_residual_y * alpha;
            const float shape_alpha = high
                ? kTrackAimShapeAlphaHigh : kTrackAimShapeAlphaLow;
            const float horizontal_shape_alpha =
                track.horizontal_center_trend_frames > 0
                ? 0.0f : shape_alpha;
            track.horizontal_reference_x +=
                (observed_aim_x - track.horizontal_reference_x) *
                horizontal_shape_alpha;
            // 语义高度始终连续回归；姿态占主导时只按同一无量纲共同边
            // 一致性降低形状校正，不再冻结若干帧后阶跃恢复。
            const float vertical_shape_alpha =
                kTrackAimVerticalShapeAlpha;
            track.aim_y += (observed_aim_y - track.aim_y) *
                vertical_shape_alpha;
        }
        // 历史 reference 只服务速度/prediction 库存，仍限制在用户配置内窗，
        // 防止不可消费状态无限累积；该投影不再决定公开 base X。
        const float horizontal_width = track.x2 - track.x1;
        const float horizontal_half_range =
            config.body_aim_range_percent / 200.0f;
        const float horizontal_range_min_x = track.x1 +
            horizontal_width * (0.5f - horizontal_half_range);
        const float horizontal_range_max_x = track.x1 +
            horizontal_width * (0.5f + horizontal_half_range);
        track.horizontal_reference_x = std::clamp(
            track.horizontal_reference_x,
            horizontal_range_min_x,
            horizontal_range_max_x);
        track.horizontal_reference_x = std::clamp(
            track.horizontal_reference_x, track.x1, track.x2);
        if (horizontal_trend_active &&
            track.horizontal_observation_initialized &&
            !box_semantics_changed) {
            // body 关联中 head 是否被检出只改变置信度来源；aim_ratio_x/y
            // 始终仍由同一 body 配置定义。短暂 head 缺失不是框语义切换，
            // 不能因此绕过 X 往返约束并暴露 OLS/预测放大量。
            const float reference_motion_x =
                track.horizontal_reference_x -
                previous_horizontal_reference_x;
            const float observation_motion_x =
                observation.aim_x - track.last_observation_aim_x;
            const float reference_magnitude = std::fabs(reference_motion_x);
            const float observation_consistency = std::fabs(
                track.horizontal_control_translation_evidence_x);
            const float observation_magnitude =
                std::fabs(observation_motion_x) * observation_consistency *
                observation_consistency;
            if (reference_magnitude > 0.0f) {
                // 水平净位移/总路程继续区分单向平移与往返轮廓；再用同窗
                // X 路程占 X/Y 有效共同平移路程的比例，区分横移与垂直姿态。
                // 两者只连续调度本帧历史 reference 变化，不读取速度、频率或场景。
                // 精确单向横移的方向效率为 1，纯水平往返的路径占比为 1，
                // 均保留 Observation 支持的普通横向运动；低效率且 Y 主导时
                // 才降低 X 轮廓摆动，超出 Observation 的趋势放大量仍只由
                // 既有方向持久度约束。
                const float direction_efficiency =
                    horizontal_direction_efficiency(track);
                const float persistence_weight =
                    direction_efficiency * direction_efficiency;
                const float horizontal_path_share =
                    horizontal_direction_path_share(track);
                const float observation_path_weight =
                    persistence_weight +
                    (1.0f - persistence_weight) * horizontal_path_share *
                        horizontal_path_share;
                const float observation_supported_magnitude =
                    std::min(reference_magnitude, observation_magnitude) *
                    observation_path_weight;
                const float excess_magnitude = std::max(
                    0.0f, reference_magnitude - observation_magnitude);
                const float supported_magnitude =
                    observation_supported_magnitude +
                    excess_magnitude * persistence_weight;
                track.horizontal_reference_x =
                    previous_horizontal_reference_x +
                    std::copysign(supported_magnitude, reference_motion_x);
                track.horizontal_reference_x = std::clamp(
                    track.horizontal_reference_x,
                    horizontal_range_min_x,
                    horizontal_range_max_x);
                track.horizontal_reference_x = std::clamp(
                    track.horizontal_reference_x, track.x1, track.x2);
            }
        }
        // Y 配置高度仍通过连续回归定义，并投影到完整目标框；X 当前 base
        // 已由 Track 归一化锚点直接导出。
        track.aim_y = std::clamp(track.aim_y, track.y1, track.y2);
        if (box_semantics_changed) {
            // 头框和身体框的尺度定义不同，切换时不把几何变化解释为速度。
            track.vx *= 0.5f;
            track.vy *= 0.5f;
            track.shape_deformation_x_frames = 0;
            track.shape_deformation_y_frames = 0;
            track.horizontal_center_trend_frames = 0;
            track.partial_visibility_x_frames = 0;
            track.partial_visibility_x_side = 0.0f;
            track.pose_deformation_y_frames = 0;
        } else {
            // 常规段仍以低 beta 消费中心残差；X 姿态段只消费两条边共同
            // 支持的预测创新。共同量相对边缘分歧越高，平移证据越强；这个
            // 无量纲一致性只调连续增益，不读取人物绝对速度或游戏速度档位。
            if (horizontal_trend_active &&
                !suppress_center_velocity_x &&
                !horizontal_maneuver_active) {
                // fast isolation 只禁止 raw residual÷dt；候选本帧另由
                // suppress_center_velocity_x 阻断。候选撤回后的稳定 OLS
                // anchor 可继续低频收敛，避免固定五帧把真实趋势也冻结。
                float anchor_velocity_x =
                    horizontal_trend.velocity_ratio * roi_width;
                if (horizontal_trend_unsupported_blend > 0.0f &&
                    robust_horizontal_velocity_valid) {
                    // 位置回到当前共同边时，速度锚也必须使用同一证据连续
                    // 交接；只冻结锚会让旧 vx 永久保留，稍后又把位置推出。
                    anchor_velocity_x +=
                        (robust_horizontal_velocity_x - anchor_velocity_x) *
                        horizontal_trend_unsupported_blend;
                }
                const float anchor_correction_x =
                    anchor_velocity_x - track.vx;
                const float anchor_gain = 1.0f - std::exp(
                    -track.prediction_dt *
                    kTrackHorizontalVelocityAnchorGainPerSecond);
                track.vx += anchor_correction_x * anchor_gain;
            }
            if (horizontal_maneuver_active &&
                !isolate_fast_velocity_x &&
                robust_horizontal_velocity_valid) {
                const float consistency_squared =
                    robust_horizontal_translation_consistency *
                    robust_horizontal_translation_consistency;
                const float consistency_fourth =
                    consistency_squared * consistency_squared;
                const float velocity_scale =
                    kTrackHorizontalVelocityBetaScaleMinimum +
                    (kTrackHorizontalVelocityBetaScaleMaximum -
                     kTrackHorizontalVelocityBetaScaleMinimum) *
                        consistency_fourth;
                track.vx += beta * velocity_scale *
                            (robust_horizontal_velocity_x - track.vx);
            } else if (!horizontal_trend_active &&
                       !suppress_center_velocity_x &&
                       !isolate_fast_velocity_x) {
                track.vx += velocity_beta_x * center_motion_residual_x /
                            track.prediction_dt;
            }
            track.vy += velocity_beta_y * center_motion_residual_y /
                        track.prediction_dt;
        }
        clamp_vector(track.vx, track.vy,
                     diagonal * kMaxTrackSpeedDiagonalsPerSecond);
        track.confidence +=
            (observation.confidence - track.confidence) * alpha;
        track.last_observation_x1 = observation.x1;
        track.last_observation_x2 = observation.x2;
        track.last_observation_aim_x = observation.aim_x;
        track.last_observation_at = track.state_at;
        track.horizontal_observation_initialized = true;
        track.last_observation_head_only = observation.head_only;
        if (current_body_reference_width > 0.0f && !track.head_only &&
            !track.aim_from_head && !observation.head_only &&
            !observation.aim_from_head) {
            const float observation_width = observation.x2 - observation.x1;
            const float half_range = config.body_aim_range_percent / 200.0f;
            const float visible_min_x = observation.x1 + observation_width *
                (0.5f - half_range);
            const float visible_max_x = observation.x1 + observation_width *
                (0.5f + half_range);
            const float reference_x = current_body_reference_x1 +
                current_body_reference_width *
                    std::clamp(track.aim_ratio_x, 0.0f, 1.0f);
            track.current_body_anchor = CurrentBodyAnchor{
                std::clamp(reference_x, visible_min_x, visible_max_x),
                visible_min_x, visible_max_x};
        }
        track.matched_observation_valid = true;
        track.matched_observation_x1 = observation.x1;
        track.matched_observation_y1 = observation.y1;
        track.matched_observation_x2 = observation.x2;
        track.matched_observation_y2 = observation.y2;
        track.matched_observation_head_only = observation.head_only;
        track.matched_observation_aim_from_head = observation.aim_from_head;
        track.predicted = false;
        track.lost_frames = 0;
        ++track.hits;
        if (track.hits >= config.min_confirmed_hits) {
            track.state = TrackState::CONFIRMED;
        }
    }

    void associate_stage(const std::vector<Observation>& observations,
                         bool high_stage, bool tentative_stage,
                         float diagonal, float roi_width,
                         std::vector<bool>& track_matched,
                         std::vector<bool>& observation_matched,
                         const AimFrame& frame) {
        std::vector<std::size_t> track_indices;
        std::vector<std::size_t> observation_indices;
        for (std::size_t ti = 0; ti < tracks.size(); ++ti) {
            // 确认/丢失轨迹先消费本置信度层的观测，暂定轨迹只能匹配
            // 剩余观测。短暂重复人体框因此不能在下一帧抢走当前人物，
            // 多个既有确认目标仍在同一层使用全局最优分配。
            const bool tentative =
                tracks[ti].state == TrackState::TENTATIVE;
            if (!track_matched[ti] && tentative == tentative_stage) {
                track_indices.push_back(ti);
            }
        }
        for (std::size_t oi = 0; oi < observations.size(); ++oi) {
            const bool high = observations[oi].confidence >=
                              config.high_confidence;
            if (!observation_matched[oi] && high == high_stage) {
                observation_indices.push_back(oi);
            }
        }
        if (track_indices.empty() || observation_indices.empty()) return;

        std::vector<std::vector<float>> costs(
            track_indices.size(),
            std::vector<float>(observation_indices.size(),
                               kInvalidAssignmentCost));
        for (std::size_t row = 0; row < track_indices.size(); ++row) {
            const Track& track = tracks[track_indices[row]];
            const float track_x = (track.x1 + track.x2) * 0.5f;
            const float track_y = (track.y1 + track.y2) * 0.5f;
            const float track_width = track.x2 - track.x1;
            const float track_height = track.y2 - track.y1;
            for (std::size_t column = 0;
                 column < observation_indices.size(); ++column) {
                const Observation& observation =
                    observations[observation_indices[column]];
                const float observation_x =
                    (observation.x1 + observation.x2) * 0.5f;
                const float observation_y =
                    (observation.y1 + observation.y2) * 0.5f;
                const float normalized_distance = center_distance(
                    track_x, track_y, observation_x, observation_y) /
                    std::max(1.0f, diagonal);
                const float iou = box_iou(track, observation);
                if (iou < config.min_iou &&
                    normalized_distance > config.max_center_distance) {
                    continue;
                }

                float shape_cost = 0.0f;
                if (track.head_only == observation.head_only) {
                    const float observation_width =
                        observation.x2 - observation.x1;
                    const float observation_height =
                        observation.y2 - observation.y1;
                    const float width_ratio = std::max(track_width,
                        observation_width) /
                        std::max(1.0f, std::min(track_width,
                                               observation_width));
                    const float height_ratio = std::max(track_height,
                        observation_height) /
                        std::max(1.0f, std::min(track_height,
                                               observation_height));
                    shape_cost = std::clamp(
                        (std::log(width_ratio) + std::log(height_ratio)) /
                            (2.0f * std::log(4.0f)),
                        0.0f, 1.0f);
                }
                float association_cost = (1.0f - iou) * 0.50f +
                    normalized_distance * 0.35f + shape_cost * 0.15f;
                if (track.id == selected_track_id &&
                    track.state == TrackState::CONFIRMED) {
                    association_cost = std::max(
                        0.0f,
                        association_cost - kSelectedTrackAssociationBias);
                }
                costs[row][column] = association_cost;
            }
        }

        const std::vector<int> assignment = minimum_cost_assignment(costs);
        for (std::size_t row = 0; row < assignment.size(); ++row) {
            if (assignment[row] < 0) continue;
            const std::size_t track_index = track_indices[row];
            const std::size_t observation_index = observation_indices[
                static_cast<std::size_t>(assignment[row])];
            if (track_matched[track_index] ||
                observation_matched[observation_index]) {
                continue;
            }
            update_matched_track(tracks[track_index],
                                 observations[observation_index], diagonal,
                                 roi_width, frame);
            track_matched[track_index] = true;
            observation_matched[observation_index] = true;
        }
    }

    void update_tracks(const std::vector<Observation>& observations,
                       const AimFrame& frame) {
        const float diagonal = std::hypot(
            static_cast<float>(frame.roi_width),
            static_cast<float>(frame.roi_height));
        const float roi_width = std::max(
            1.0f, static_cast<float>(frame.roi_width));
        predict_tracks(frame.captured_at, diagonal);
        std::vector<bool> track_matched(tracks.size(), false);
        std::vector<bool> observation_matched(observations.size(), false);
        associate_stage(observations, true, false, diagonal, roi_width,
                         track_matched, observation_matched, frame);
        associate_stage(observations, true, true, diagonal, roi_width,
                         track_matched, observation_matched, frame);
        associate_stage(observations,
                        false,
                        false,
                        diagonal,
                        roi_width,
                        track_matched,
                        observation_matched, frame);
        associate_stage(observations,
                        false,
                        true,
                        diagonal,
                        roi_width,
                        track_matched,
                        observation_matched, frame);

        for (std::size_t index = 0; index < tracks.size(); ++index) {
            if (track_matched[index]) {
                tracks[index].last_observation_sequence = frame.sequence;
                tracks[index].last_observation_epoch = frame.observation_epoch;
                continue;
            }
            Track& track = tracks[index];
            track.raw_observation_pair_valid = false;
            // 没有相邻观测时不能跨缺帧沿用形变保持；重新匹配后必须从
            // 新的连续观测重新建立宽高与中心创新证据。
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
            if (track.state == TrackState::CONFIRMED ||
                track.state == TrackState::LOST) {
                track.state = TrackState::LOST;
                track.confidence *= 0.85f;
            }
        }

        for (std::size_t index = 0; index < observations.size(); ++index) {
            if (observation_matched[index] ||
                observations[index].confidence < config.high_confidence) {
                continue;
            }
            const Observation& observation = observations[index];
            tracks.push_back({
                next_track_id_advance(),
                config.min_confirmed_hits <= 1
                    ? TrackState::CONFIRMED
                    : TrackState::TENTATIVE,
                observation.x1, observation.y1,
                observation.x2, observation.y2,
                observation.aim_x, observation.aim_y,
                observation.aim_ratio_x, observation.aim_ratio_y,
                0.0f, 0.0f, observation.confidence,
                1, 0, false, observation.head_only,
                observation.aim_from_head, observation.head_aim,
                1.0f / 240.0f, frame.captured_at});
            Track& created_track = tracks.back();
            if (!observation.head_only) {
                append_horizontal_trend(
                    created_track, frame.captured_at,
                    (observation.x1 + observation.x2) * 0.5f / roi_width);
                append_horizontal_direction_history(
                    created_track, frame.captured_at,
                    (observation.x1 + observation.x2) * 0.5f / roi_width,
                    (observation.y1 + observation.y2) * 0.5f /
                        std::max(1.0f, static_cast<float>(frame.roi_height)),
                    (observation.y1 + observation.y2) * 0.5f /
                        std::max(1.0f, static_cast<float>(frame.roi_height)));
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
            created_track.matched_observation_aim_from_head =
                observation.aim_from_head;
        }

        tracks.erase(std::remove_if(tracks.begin(), tracks.end(),
            [&](const Track& track) {
                const int limit = track.state == TrackState::TENTATIVE
                    ? 1 : config.max_lost_frames;
                return track.lost_frames > limit;
            }), tracks.end());
    }

    std::uint64_t next_track_id_advance() noexcept {
        const std::uint64_t value = next_track_id++;
        if (next_track_id == 0) next_track_id = 1;
        return value;
    }

    Track* select_target(const AimFrame& frame) noexcept {
        if (switch_cooldown > 0) --switch_cooldown;
        const float center_x = frame.control_center_x;
        const float center_y = frame.control_center_y;
        acquisition_range_radius = std::max(
            1.0f, std::min(frame.roi_width, frame.roi_height) * 0.5f *
                config.acquisition_range_percent / 100.0f);
        active_range_radius = acquisition_range_radius;
        range_locked = false;
        range_allows_control = false;
        const float diagonal = std::max(
            1.0f,
            std::hypot(
                frame.roi_width *
                    frame.source_pixels_per_roi_pixel_x * 0.5f,
                frame.roi_height *
                    frame.source_pixels_per_roi_pixel_y * 0.5f));
        auto score = [&](const Track& track) {
            float value = std::hypot(
                (current_horizontal_aim_x(track) - center_x) *
                    frame.source_pixels_per_roi_pixel_x,
                (track.aim_y - center_y) *
                    frame.source_pixels_per_roi_pixel_y) / diagonal;
            value += (1.0f - track.confidence) * 0.25f;
            if (track.predicted) value += 0.30f;
            if (track.id == selected_track_id) {
                value -= kSelectedTrackIdentityBias;
            }
            return value;
        };

        const auto range_distance = [&](const Track& track) {
            return std::hypot(
                current_horizontal_aim_x(track) - center_x,
                track.aim_y - center_y);
        };
        const auto within_active_range = [&](const Track& track) {
            // 当前实测框已进入圆内时，贴脸截断造成的高位瞄点不应阻止接管。
            // 滑行轨迹仍按瞄点判门，不能凭旧大框延续额外控制资格。
            if (!track.predicted && track.matched_observation_valid) {
                const float nearest_x = std::clamp(center_x,
                    track.matched_observation_x1, track.matched_observation_x2);
                const float nearest_y = std::clamp(center_y,
                    track.matched_observation_y1, track.matched_observation_y2);
                return std::hypot(nearest_x - center_x, nearest_y - center_y) <=
                    active_range_radius;
            }
            return range_distance(track) <= active_range_radius;
        };

        Track* current = nullptr;
        for (auto& track : tracks) {
            if (track.id == selected_track_id &&
                track.state != TrackState::TENTATIVE) {
                current = &track;
                break;
            }
        }
        if (current && frame.lock_active) {
            constexpr float kMinimumLockedRangeRatio = 0.35f;
            constexpr float kBoxMarginRatio = 0.50f;
            const float current_distance = range_distance(*current);
            const float box_radius = std::hypot(
                current->x2 - current->x1,
                current->y2 - current->y1) * 0.5f;
            const float minimum_radius =
                acquisition_range_radius * kMinimumLockedRangeRatio;
            active_range_radius = std::clamp(
                std::max(minimum_radius,
                         current_distance + box_radius * kBoxMarginRatio),
                minimum_radius, acquisition_range_radius);
            range_locked = true;
        }

        Track* best = nullptr;
        float current_score = current
            ? score(*current) : std::numeric_limits<float>::max();
        float best_score = std::numeric_limits<float>::max();
        for (auto& track : tracks) {
            if (track.state == TrackState::TENTATIVE) continue;
            const float value = score(track);
            // 新挑战者必须由当前帧真实观测支持，不能因为另一条滑行轨迹的
            // 外推分数暂时更优就切换锁定。动态范围仅筛选挑战者和控制，
            // 所有轨迹仍已在前序观测/估计阶段完整更新。
            if (!track.predicted &&
                within_active_range(track) &&
                value < best_score) {
                best = &track;
                best_score = value;
            }
        }

        if (!current) {
            selected_track_id = best ? best->id : 0;
            leading_track_id = 0;
            leading_frames = 0;
            if (best) {
                range_allows_control =
                    within_active_range(*best);
            }
            return best;
        }
        range_allows_control =
            within_active_range(*current);
        if (!best || best->id == current->id || switch_cooldown > 0 ||
            best_score >= current_score * (1.0f - config.switch_margin)) {
            leading_track_id = 0;
            leading_frames = 0;
            return current;
        }
        if (leading_track_id == best->id) {
            ++leading_frames;
        } else {
            leading_track_id = best->id;
            leading_frames = 1;
        }
        if (leading_frames >= config.switch_confirm_frames) {
            selected_track_id = best->id;
            leading_track_id = 0;
            leading_frames = 0;
            switch_cooldown = config.switch_cooldown_frames;
            range_allows_control =
                within_active_range(*best);
            return best;
        }
        return current;
    }

    void record_issued_command(const AimFrame& frame,
                               std::chrono::steady_clock::time_point issued_at,
                               float dx_counts,
                               float dy_counts) noexcept {
        // lock_active=false 时 Runtime 不会发送物理命令，历史必须记录零而
        // 不是预计算结果，否则延迟模型会补偿一段从未发生的相机响应。
        // 覆盖旧槽前保存最大模型事件时间；完成时间可重排，不能只存最后发行时间。
        if (!zero_anchor_history.initialized) {
            zero_anchor_history.first_issued_at = issued_at;
            zero_anchor_history.first_sequence = frame.sequence;
            zero_anchor_history.initialized = true;
        }
        if (issued_command_count == issued_commands.size()) {
            const auto& old = issued_commands[issued_command_next];
            const auto stamp = old.issued_at;
            if (!zero_anchor_history.evicted || stamp > zero_anchor_history.evicted_latest_at ||
                (stamp == zero_anchor_history.evicted_latest_at && old.sequence > zero_anchor_history.evicted_latest_sequence)) {
                zero_anchor_history.evicted_latest_at = stamp;
                zero_anchor_history.evicted_latest_sequence = old.sequence;
            }
            zero_anchor_history.evicted = true;
        }
        IssuedCommand& entry = issued_commands[issued_command_next];
        entry.sequence = frame.sequence;
        entry.issued_at = issued_at;
        entry.backend_completed_at = {};
        entry.dx_counts = frame.lock_active ? dx_counts : 0.0f;
        entry.dy_counts = frame.lock_active ? dy_counts : 0.0f;
        entry.backend_completed = false;
        issued_command_next =
            (issued_command_next + 1U) % issued_commands.size();
        issued_command_count = std::min(
            issued_command_count + 1U, issued_commands.size());
    }

    bool record_backend_completed_command(
            std::uint64_t sequence,
            std::chrono::steady_clock::time_point backend_completed_at,
            int dx_counts,
            int dy_counts) noexcept {
        if (sequence == 0 ||
            backend_completed_at ==
                std::chrono::steady_clock::time_point{}) {
            return false;
        }
        for (std::size_t offset = 0;
             offset < issued_command_count; ++offset) {
            const std::size_t index =
                (issued_command_next + issued_commands.size() - 1U - offset) %
                issued_commands.size();
            IssuedCommand& candidate = issued_commands[index];
            if (candidate.sequence != sequence) continue;
            if (candidate.backend_completed ||
                backend_completed_at < candidate.issued_at) {
                return false;
            }
            const bool confirms_requested_command =
                candidate.dx_counts == static_cast<float>(dx_counts) &&
                candidate.dy_counts == static_cast<float>(dy_counts);
            const bool confirms_no_command_applied =
                dx_counts == 0 && dy_counts == 0;
            if (!confirms_requested_command &&
                !confirms_no_command_applied) {
                return false;
            }
            candidate.dx_counts = static_cast<float>(dx_counts);
            candidate.dy_counts = static_cast<float>(dy_counts);
            candidate.backend_completed_at = backend_completed_at;
            candidate.backend_completed = true;
            return true;
        }
        return false;
    }

    std::pair<float, float> issued_command_at_delay(
            std::chrono::steady_clock::time_point query_at,
            float delay_seconds) const noexcept {
        const auto effective_at = query_at -
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::duration<float>(delay_seconds));
        const IssuedCommand* best = nullptr;
        for (std::size_t offset = 0; offset < issued_command_count; ++offset) {
            const std::size_t index =
                (issued_command_next + issued_commands.size() - 1U - offset) %
                issued_commands.size();
            const IssuedCommand& candidate = issued_commands[index];
            const auto command_effective_at = candidate.issued_at;
            // 按最新控制起点选择，同刻保留较晚发行者；B不改变预计作用时间。
            if (command_effective_at <= effective_at &&
                (!best || command_effective_at >
                    best->issued_at)) {
                best = &candidate;
            }
        }
        if (!best) return {0.0f, 0.0f};
        const float age_seconds = static_cast<float>(
            std::chrono::duration<double>(
                effective_at -
                best->issued_at)
                .count());
        if (age_seconds > kControllerCommandHistoryMaximumAgeSeconds) {
            return {0.0f, 0.0f};
        }
        return {best->dx_counts, best->dy_counts};
    }

    std::pair<float, float> delayed_issued_command(
            std::chrono::steady_clock::time_point query_at) const
            noexcept {
        const float delay_seconds = config.control_delay_ms / 1000.0f;
        return issued_command_at_delay(query_at, delay_seconds);
    }

    PendingIssuedCommandInventory pending_issued_command_inventory(
            std::chrono::steady_clock::time_point query_at) const
            noexcept {
        if (config.control_delay_ms <= 0.0f) {
            return {};
        }
        const auto effective_at = query_at -
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::duration<float>(
                    config.control_delay_ms / 1000.0f));
        const float delay_seconds = config.control_delay_ms / 1000.0f;
        PendingIssuedCommandInventory inventory;
        for (std::size_t offset = 0; offset < issued_command_count; ++offset) {
            const std::size_t index =
                (issued_command_next + issued_commands.size() - 1U - offset) %
                issued_commands.size();
            const IssuedCommand& candidate = issued_commands[index];
            const auto command_effective_at = candidate.issued_at;
            if (command_effective_at <= effective_at) continue;
            if (command_effective_at <= query_at) {
                if (candidate.backend_completed) {
                    const float age_seconds = static_cast<float>(
                        std::chrono::duration<double>(
                            query_at - candidate.issued_at)
                            .count());
                    const float remaining_age_weight = std::clamp(
                        1.0f - age_seconds / delay_seconds, 0.0f, 1.0f);
                    inventory.backend_completed_weighted_x +=
                        candidate.dx_counts * remaining_age_weight;
                }
                inventory.net_x += candidate.dx_counts;
                inventory.net_y += candidate.dy_counts;
                inventory.absolute_x += std::fabs(candidate.dx_counts);
                inventory.absolute_y += std::fabs(candidate.dy_counts);
                inventory.has_positive_x = inventory.has_positive_x ||
                    candidate.dx_counts > 0.0f;
                inventory.has_negative_x = inventory.has_negative_x ||
                    candidate.dx_counts < 0.0f;
            }
        }
        return inventory;
    }

    PendingIssuedCommandInventory execution_command_inventory(
            const AimFrame& frame, std::chrono::steady_clock::time_point at) const noexcept {
        auto inventory = pending_issued_command_inventory(at);
        if (!frame.external_motion.enabled || config.control_delay_ms <= 0.0f) return inventory;
        const float delay_seconds = config.control_delay_ms / 1000.0f;
        const auto cutoff = at - std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<float>(delay_seconds));
        // process已验证该区间完整。这里只合成物理执行库存视图；外部
        // 回执不进入issued_commands，不能被Aim的零回执或reset改写。
        for (const auto& event : frame.external_motion.events) {
            if (event.issued_at <= cutoff || event.issued_at > at) continue;
            const float x = static_cast<float>(event.dx_counts);
            const float y = static_cast<float>(event.dy_counts);
            const float age = std::chrono::duration<float>(at - event.issued_at).count();
            inventory.net_x += x; inventory.net_y += y;
            inventory.absolute_x += std::fabs(x); inventory.absolute_y += std::fabs(y);
            inventory.backend_completed_weighted_x += x * std::clamp(1.0f - age / delay_seconds, 0.0f, 1.0f);
            inventory.has_positive_x = inventory.has_positive_x || x > 0.0f;
            inventory.has_negative_x = inventory.has_negative_x || x < 0.0f;
        }
        return inventory;
    }

    struct PredictionBackgroundPairX {
        float world_left_dx_roi = 0.0f;
        float world_right_dx_roi = 0.0f;
        float source_dt = 0.0f;
        float world_velocity_roi = 0.0f;
        float measurement_counts = 0.0f;
        bool valid = false;
    };

    // 探针：只验证同源帧对并消除相机坐标平移，不读取控制状态或 plant。
    PredictionBackgroundPairX prediction_background_pair_x(
            const AimFrame& frame, const Track& track) const noexcept {
        const auto& background = frame.background_motion_x;
        if (background.status != AimBackgroundMotionStatus::VALID ||
            !std::isfinite(background.dx_roi_pixels) ||
            !std::isfinite(background.min_response) ||
            !std::isfinite(background.disagreement_roi_pixels) ||
            !std::isfinite(background.dx_roi_pixels *
                frame.source_pixels_per_roi_pixel_x) ||
            background.min_response < 0.0f ||
            background.disagreement_roi_pixels < 0.0f ||
            background.usable_patch_count < 2 ||
            background.observation_epoch == 0 ||
            !track.raw_observation_pair_valid ||
            background.sequence != frame.sequence ||
            background.previous_sequence != track.raw_previous_sequence ||
            background.captured_at != frame.captured_at ||
            background.previous_captured_at != track.raw_previous_at ||
            background.previous_captured_at >= background.captured_at ||
            background.previous_sequence >= background.sequence ||
            background.observation_epoch != frame.observation_epoch ||
            background.observation_epoch != track.raw_previous_epoch) {
            return {};
        }
        PredictionBackgroundPairX result;
        result.world_left_dx_roi = track.horizontal_raw_left_motion_x -
            background.dx_roi_pixels;
        result.world_right_dx_roi = track.horizontal_raw_right_motion_x -
            background.dx_roi_pixels;
        result.source_dt = std::chrono::duration<float>(
            background.captured_at - background.previous_captured_at).count();
        result.valid = std::isfinite(result.world_left_dx_roi) &&
            std::isfinite(result.world_right_dx_roi) &&
            std::isfinite(result.source_dt) && result.source_dt > 0.0f;
        // 准备策略和消费预测共享真实源间隔的派生资格；有限输入也可能在
        // 速度除法或 FOV 换算溢出，此时只撤回 forecast，不清基础反馈状态。
        const float world_common = common_edge_motion(result.world_left_dx_roi,
            result.world_right_dx_roi);
        result.world_velocity_roi = world_common / result.source_dt;
        const float source_world_velocity = result.world_velocity_roi *
            frame.source_pixels_per_roi_pixel_x;
        const float counts_per_roi = frame.source_pixels_per_roi_pixel_x * config.counts_per_pixel_x;
        result.measurement_counts = world_common * counts_per_roi;
        result.valid = result.valid && std::isfinite(world_common) &&
            std::isfinite(result.world_velocity_roi) && std::isfinite(source_world_velocity) &&
            std::isfinite(counts_per_roi) && counts_per_roi > 0.0f &&
            std::isfinite(result.measurement_counts) &&
            std::isfinite(result.measurement_counts / result.source_dt);
        return result;
    }

    std::pair<float, float> stable_prediction_world_velocity(
            const AimFrame& frame, const Track& track) noexcept {
        if (!frame.lock_active || controller_track_id != track.id) {
            prediction_world_velocity_x = 0.0f;
            prediction_world_velocity_y = 0.0f;
            prediction_motion_candidate_x_seconds = 0.0f;
            prediction_motion_candidate_y_seconds = 0.0f;
            prediction_candidate_low_motion_x_frames = 0;
            prediction_candidate_low_motion_y_frames = 0;
            prediction_external_motion_evidence_x = false;
            prediction_world_interval_evidence = {};
            prediction_world_interval_position = 0.0f;
            prediction_world_interval_velocity = 0.0f;
            prediction_external_motion_evidence_y = false;
            prediction_forecast_applied = false;
            prediction_offset_x = 0.0f;
            prediction_offset_y = 0.0f;
            prediction_low_motion_x_frames = 0;
            prediction_low_motion_y_frames = 0;
            return {0.0f, 0.0f};
        }
        // 真机 5288dd9 Run 已把开关次数降到 11 段，但仍会在预测追上、
        // 控制停发五帧后把“已到提前点”误判为人物静止，随后退回基础点并
        // 再次预测。停止只接受逐轴连续五帧同时满足低世界运动测量和低屏幕
        // 相对速度；两者任一仍在运动都说明只是相机反馈抵消，不能释放。
        // 控制是否停发不再作为证据。非零速度起伏统一慢速滤波，避免 lead
        // 每帧跳动。
        const auto stop_measurement = [&](float world_measurement,
                                          float relative_velocity,
                                          float source_scale,
                                          float counts_per_pixel,
                                          float prediction_velocity) {
            const float relative_counts = relative_velocity * source_scale *
                track.prediction_dt * counts_per_pixel *
                kControllerFeedforwardVelocityScale;
            // 命令补偿后的世界测量仍负责前置候选建立；进入这里后，只在
            // 屏幕相对运动与已确认 prediction 同向且幅值更大时允许它跨越
            // 补偿低谷。静止目标的相机归位不能从零建立 prediction，也就
            // 不会被 Y 轴反拉保护误当成真实运动方向。
            const bool relative_motion_confirms_world_motion =
                relative_counts * prediction_velocity > 0.0f;
            return relative_motion_confirms_world_motion &&
                    std::fabs(relative_counts) > std::fabs(world_measurement)
                ? relative_counts : world_measurement;
        };
        const auto update_prediction_axis = [&](
                float feedforward, float world_measurement,
                float relative_velocity, float source_scale,
                float counts_per_pixel, float establishment_seconds,
                float& prediction_velocity,
                int& low_motion_frames, float& candidate_seconds,
                int& candidate_low_motion_frames,
                bool& external_motion_evidence, float measurement_dt,
                bool precise_background) {
            if (precise_background) {
                const auto& evidence = prediction_world_interval_evidence;
                const bool source_motion_expired = evidence.zero_gap_elapsed_seconds >=
                    kPredictionStaticReleaseConfirmSeconds;
                if (source_motion_expired) {
                    prediction_velocity = 0.0f;
                    low_motion_frames = 0;
                    candidate_seconds = 0.0f;
                    candidate_low_motion_frames = 0;
                    external_motion_evidence = false;
                    prediction_world_interval_velocity = 0.0f;
                    prediction_world_interval_position = 0.0f;
                    prediction_world_interval_evidence = {};
                    return;
                }
                // 当前真实共同平移反向不能继承旧方向的候选资格。
                if (candidate_seconds * evidence.direction < 0.0f) {
                    candidate_seconds = 0.0f;
                }
                if (std::fabs(candidate_seconds) < establishment_seconds) {
                    if (evidence.direction == 0.0f ||
                        evidence.consistent_elapsed_seconds < establishment_seconds) {
                        prediction_velocity = 0.0f;
                        low_motion_frames = 0;
                        return;
                    }
                    // The qualified interval estimate is ROI pixels/second;
                    // this state is counts/second. Never seed from controller M/PI.
                    const double qualified_seed = static_cast<double>(prediction_world_interval_velocity) *
                        source_scale * counts_per_pixel;
                    if (!std::isfinite(qualified_seed) ||
                        std::fabs(qualified_seed) > std::numeric_limits<float>::max()) {
                        prediction_velocity = 0.0f;
                        return;
                    }
                    candidate_seconds = evidence.direction * establishment_seconds;
                    prediction_velocity = static_cast<float>(qualified_seed);
                    candidate_low_motion_frames = 0;
                    low_motion_frames = 0;
                    return;
                }
                candidate_low_motion_frames = 0;
                low_motion_frames = 0;
                // 仅替换来源见证/停止职责；与原 helper 非停止分支完全相同的
                // counts/s 换算、2/s 低通和运算顺序保持不变。
                const float safe_dt = std::max(measurement_dt, 0.001f);
                const float target_velocity = feedforward / safe_dt;
                const float alpha = 1.0f - std::exp(
                    -kPredictionWorldMotionGainPerSecond * safe_dt);
                prediction_velocity += (target_velocity - prediction_velocity) * alpha;
                return;
            }
            if (!precise_background && !external_motion_evidence &&
                std::fabs(candidate_seconds) < establishment_seconds) {
                if (!aim::detail::update_prediction_motion_candidate(
                        world_measurement,
                        kPredictionWorldMotionMinimumCounts,
                        measurement_dt, establishment_seconds,
                        kPredictionEstablishmentLowMotionGraceFrames,
                        candidate_seconds, candidate_low_motion_frames)) {
                    prediction_velocity = 0.0f;
                    low_motion_frames = 0;
                    return;
                }
            }
            candidate_low_motion_frames = 0;
            aim::detail::update_prediction_velocity_axis(
                feedforward,
                precise_background ? world_measurement : stop_measurement(
                    world_measurement, relative_velocity, source_scale,
                    counts_per_pixel, prediction_velocity),
                measurement_dt, kPredictionWorldMotionMinimumCounts,
                kPredictionStaticReleaseConfirmFrames,
                kPredictionWorldMotionGainPerSecond,
                kPredictionWorldMotionReleasePerSecond,
                prediction_velocity, low_motion_frames);
            if (low_motion_frames >= kPredictionStaticReleaseConfirmFrames) {
                prediction_velocity = 0.0f;
                low_motion_frames = 0;
                candidate_seconds = 0.0f;
                candidate_low_motion_frames = 0;
                external_motion_evidence = false;
                if (precise_background) {
                    prediction_world_interval_evidence = {};
                    prediction_world_interval_position = 0.0f;
                    prediction_world_interval_velocity = 0.0f;
                }
            }
        };
        const auto background_pair = prediction_background_pair_x(frame, track);
        bool precise_background_x = false;
        float prediction_measurement_x = 0.0f;
        float prediction_feedforward_x = 0.0f;
        float prediction_measurement_dt_x = track.prediction_dt;
        const float prediction_counts_per_roi_pixel_x =
            frame.source_pixels_per_roi_pixel_x * config.counts_per_pixel_x;
        if (background_pair.valid &&
            std::isfinite(prediction_counts_per_roi_pixel_x) &&
            prediction_counts_per_roi_pixel_x > 0.0f) {
            // 先逐边消除同源相机位移，再提取共同世界平移；
            // 世界边异向或无共同平移时，零仍是有效观测。
            const float world_dx_roi = common_edge_motion(
                background_pair.world_left_dx_roi,
                background_pair.world_right_dx_roi);
            const float measurement_counts = world_dx_roi *
                prediction_counts_per_roi_pixel_x;
            if (std::isfinite(measurement_counts) &&
                std::isfinite(measurement_counts /
                    std::max(background_pair.source_dt, 0.001f))) {
                precise_background_x = true;
                prediction_measurement_x = measurement_counts;
                prediction_feedforward_x = measurement_counts;
                prediction_measurement_dt_x = background_pair.source_dt;
            }
        }
        if (precise_background_x) {
            // 同源双边共同方向负责运动资格，中心平移负责幅度；否则零先验
            // 会被宽度往返产生的边区间永久锁在较慢一边。单边/异向形变仍
            // 沿用保守区间投影，不能单凭中心漂移建立人物运动资格。
            const float projected_motion = prediction_measurement_x != 0.0f
                ? 0.5f * background_pair.world_left_dx_roi +
                  0.5f * background_pair.world_right_dx_roi
                : std::clamp(
                    prediction_world_interval_velocity * prediction_measurement_dt_x,
                    std::min(background_pair.world_left_dx_roi,
                             background_pair.world_right_dx_roi),
                    std::max(background_pair.world_left_dx_roi,
                             background_pair.world_right_dx_roi));
            const float observed_velocity = projected_motion / prediction_measurement_dt_x;
            const float alpha = prediction_measurement_dt_x /
                (kTrackingTargetMotionFilterTimeSeconds + prediction_measurement_dt_x);
            const float next_velocity = prediction_world_interval_velocity +
                alpha * (observed_velocity - prediction_world_interval_velocity);
            const float observed_counts = projected_motion * prediction_counts_per_roi_pixel_x;
            if (std::isfinite(next_velocity) && std::isfinite(observed_counts)) {
                prediction_world_interval_velocity = next_velocity;
                const float roi_width = static_cast<float>(std::max(frame.roi_width, 1));
                if (!prediction_world_interval_evidence.initialized) {
                    update_axis_motion_evidence(prediction_world_interval_evidence,
                        prediction_world_interval_position,
                        frame.background_motion_x.previous_captured_at);
                }
                prediction_world_interval_position += common_edge_motion(
                    background_pair.world_left_dx_roi,
                    background_pair.world_right_dx_roi) / roi_width;
                update_axis_motion_evidence(prediction_world_interval_evidence,
                    prediction_world_interval_position, frame.captured_at);
                prediction_feedforward_x = observed_counts;
            }
        }
        prediction_axis_measurement_x = prediction_measurement_x;
        update_prediction_axis(
            prediction_feedforward_x, prediction_measurement_x, track.vx,
            frame.source_pixels_per_roi_pixel_x, config.counts_per_pixel_x,
            kPredictionHorizontalMotionEstablishmentSeconds,
            prediction_world_velocity_x, prediction_low_motion_x_frames,
            prediction_motion_candidate_x_seconds,
            prediction_candidate_low_motion_x_frames,
            prediction_external_motion_evidence_x,
            prediction_measurement_dt_x, precise_background_x);
        // Diagnostic only: no independently observed Y world source exists.
        // Keep the complete tracking Y feedback; withdraw only prediction Y.
        prediction_world_velocity_y = 0.0f;
        prediction_low_motion_y_frames = 0;
        prediction_motion_candidate_y_seconds = 0.0f;
        prediction_candidate_low_motion_y_frames = 0;
        prediction_external_motion_evidence_y = false;
        if (prediction_world_velocity_x == 0.0f &&
            prediction_world_velocity_y == 0.0f) {
            return {0.0f, 0.0f};
        }
        // 独立状态已经是 counts/second；这里只换算为检测 ROI 像素/秒，
        // 调用者直接乘固定预测秒数，不再除以瞬时 prediction_dt。
        return {
            prediction_world_velocity_x /
                (config.counts_per_pixel_x *
                 frame.source_pixels_per_roi_pixel_x),
            prediction_world_velocity_y /
                (config.counts_per_pixel_y *
                 frame.source_pixels_per_roi_pixel_y)};
    }

    void reset_controller() noexcept {
        prediction_source_gap_preserved = false;
        prediction_last_valid_source_at = {};
        model_residual_x = {};
        prediction_axis_measurement_x = 0.0f;
        prediction_y_feedforward = 0.0f;
        prediction_y_measurement = 0.0f;
        legacy_background_rate_x = 0.0f;
        legacy_feedforward_interval_x = 0.0f;
        legacy_background_rate_active_x = false;
        prediction_forecast_applied = false;
        controller_track_id = 0;
        tracking_filtered_integral_x = 0.0f;
        tracking_filtered_proportional_x = 0.0f;
        filtered_x = 0.0f;
        filtered_y = 0.0f;
        shaped_x = 0.0f;
        shaped_y = 0.0f;
        residual_x = 0.0f;
        quantization_request_direction_x = 0;
        residual_y = 0.0f;
        feedforward_x = 0.0f;
        feedforward_y = 0.0f;
        tracking_previous_error_x = 0.0f;
        tracking_previous_control_center_x = 0.0f;
        tracking_error_derivative_x = 0.0f;
        tracking_error_derivative_initialized = false;
        tracking_target_velocity_counts_per_second_x = 0.0f;
        tracking_previous_velocity_measurement_valid_x = false;
        tracking_world_motion_observed_x = false;
        world_motion_measurement_x = 0.0f;
        world_motion_measurement_y = 0.0f;
        prediction_world_velocity_x = 0.0f;
        prediction_world_velocity_y = 0.0f;
        prediction_motion_candidate_x_seconds = 0.0f;
        prediction_motion_candidate_y_seconds = 0.0f;
        prediction_candidate_low_motion_x_frames = 0;
        prediction_candidate_low_motion_y_frames = 0;
        prediction_external_motion_evidence_x = false;
        prediction_world_interval_evidence = {};
            prediction_world_interval_position = 0.0f;
            prediction_world_interval_velocity = 0.0f;
        prediction_external_motion_evidence_y = false;
        prediction_offset_x = 0.0f;
        prediction_offset_y = 0.0f;
        prediction_control_offset_x = 0.0f;
        prediction_control_offset_y = 0.0f;
        prediction_pending_projection_x = 0.0f;
        prediction_opposite_public_brake_x_frames = 0;
        prediction_low_motion_x_frames = 0;
        prediction_low_motion_y_frames = 0;
        issued_commands = {};
        issued_command_next = 0;
        issued_command_count = 0;
        zero_anchor_history = {};
        previous_command_x = 0.0f;
        previous_command_y = 0.0f;
        controller_at = {};
        controller_initialized = false;
        controller_lock_active = false;
        controller_has_history = false;
        shaper_initialized = false;
    }

    void clear_prediction_policy_state() noexcept {
        prediction_source_gap_preserved = false;
        prediction_last_valid_source_at = {};
        prediction_axis_measurement_x = 0.0f;
        prediction_y_feedforward = 0.0f;
        prediction_y_measurement = 0.0f;
        lead_track_id = 0;
        lead_active = false;
        lead_axis_active_x = false;
        lead_axis_active_y = false;
        lead_ever_activated = false;
        lead_rearm_ready = true;
        prediction_pullback_hold_x = false;
        prediction_pullback_hold_y = false;
        prediction_pullback_direction_x = 0.0f;
        prediction_pullback_direction_y = 0.0f;
        prediction_pullback_hold_time_x = 0.0f;
        prediction_pullback_hold_time_y = 0.0f;
        lead_timing.reset();
        lead_direction_x = 0.0f;
        lead_direction_y = 0.0f;
        prediction_world_velocity_x = 0.0f;
        prediction_world_velocity_y = 0.0f;
        prediction_motion_candidate_x_seconds = 0.0f;
        prediction_motion_candidate_y_seconds = 0.0f;
        prediction_candidate_low_motion_x_frames = 0;
        prediction_candidate_low_motion_y_frames = 0;
        prediction_external_motion_evidence_x = false;
        prediction_world_interval_evidence = {};
            prediction_world_interval_position = 0.0f;
            prediction_world_interval_velocity = 0.0f;
        prediction_external_motion_evidence_y = false;
        prediction_offset_x = 0.0f;
        prediction_offset_y = 0.0f;
        prediction_control_offset_x = 0.0f;
        prediction_control_offset_y = 0.0f;
        prediction_pending_projection_x = 0.0f;
        prediction_opposite_public_brake_x_frames = 0;
        prediction_low_motion_x_frames = 0;
        prediction_low_motion_y_frames = 0;
        prediction_forecast_applied = false;
    }

    void prepare_prediction_policy(const AimFrame& frame, const Track& track) noexcept {
        const auto background_pair = prediction_background_pair_x(frame, track);
        const bool enabled = config.enable_prediction &&
            (frame.lock_active || !config.enable_delay_compensation) &&
            !track.predicted && background_pair.valid;
        const bool lifecycle_changed = prediction_policy_track_id != track.id ||
            prediction_policy_epoch != frame.observation_epoch;
        const bool was_source_gap = prediction_source_gap_preserved;
        const float source_gap_seconds = std::chrono::duration<float>(
            frame.captured_at - prediction_last_valid_source_at).count();
        // 缺测撤销本帧预测，不等同于结束已建立的目标生命周期。只在既有
        // 静止释放时域内暂存资格；恢复必须由当前同源双边共同支持原方向。
        const bool preserve_source_state = !lifecycle_changed &&
            config.enable_prediction && config.control_delay_ms > 0.0f &&
            frame.lock_active && !track.predicted && lead_active &&
            std::fabs(prediction_motion_candidate_x_seconds) >=
                kPredictionHorizontalMotionEstablishmentSeconds &&
            prediction_last_valid_source_at != std::chrono::steady_clock::time_point{} &&
            source_gap_seconds > 0.0f &&
            source_gap_seconds < kPredictionStaticReleaseConfirmSeconds &&
            (!enabled || (was_source_gap &&
                background_pair.world_left_dx_roi * lead_direction_x > 0.0f &&
                background_pair.world_right_dx_roi * lead_direction_x > 0.0f));
        if (((enabled != frame_prediction_enabled || was_source_gap) &&
             !preserve_source_state) || lifecycle_changed ||
            (config.enable_delay_compensation && !frame.lock_active)) {
            // 来源暂缺撤销估计与请求；已提交参考在公开出口按原预算回收。
            // 重入仍属于同一次激活，不能伪装成首次启动。
            const bool same_activation_lifecycle = !lifecycle_changed &&
                config.enable_prediction &&
                (frame.lock_active || !config.enable_delay_compensation);
            const bool previously_activated = lead_ever_activated;
            clear_prediction_policy_state();
            if (same_activation_lifecycle) {
                lead_track_id = track.id;
                lead_ever_activated = previously_activated;
            }
        }
        if (enabled && was_source_gap && preserve_source_state) {
            // 只累计恢复帧真实观测区间，缺口时间不计作连续运动见证。
            prediction_world_interval_evidence.last_at =
                frame.background_motion_x.previous_captured_at;
        }
        prediction_source_gap_preserved = !enabled && preserve_source_state;
        if (enabled) prediction_last_valid_source_at = frame.captured_at;
        frame_prediction_enabled = enabled;
        prediction_policy_track_id = track.id;
        prediction_policy_epoch = frame.observation_epoch;
    }

    LeadProjection projected_aim_point(
        const AimFrame& frame,
        const Track& track,
        std::chrono::steady_clock::time_point control_at) noexcept {
        // 部分身体沿用当前稳定边所确定的身体参考位置，其余仍使用 Track
        // 比例点；历史 OLS reference 不参与当前基础点计算。
        const float half_range = config.body_aim_range_percent / 200.0f;
        float range_min_x = track.x1 + (track.x2 - track.x1) *
            (0.5f - half_range);
        float range_max_x = track.x1 + (track.x2 - track.x1) *
            (0.5f + half_range);
        if (track.current_body_anchor) {
            const auto& anchor = *track.current_body_anchor;
            range_min_x = std::max(range_min_x, anchor.visible_min_x);
            range_max_x = std::min(range_max_x, anchor.visible_max_x);
            if (range_min_x > range_max_x) {
                // 旧 Track 内窗与当前可见窗不相交时，以新观测为准；不能
                // 把失效交集传给 clamp，也不能投回已经不可见的旧框区域。
                range_min_x = anchor.visible_min_x;
                range_max_x = anchor.visible_max_x;
            }
        }
        // 配置范围只作几何安全投影；prediction 层仍独立处理提前量。
        const float base_x = std::clamp(
            current_horizontal_aim_x(track),
            range_min_x,
            range_max_x);
        const float base_y = std::clamp(track.aim_y, track.y1, track.y2);
        LeadProjection projection;
        projection.base_x = base_x;
        projection.base_y = base_y;
        projection.delay_compensated_x = base_x;
        projection.delay_compensated_y = base_y;
        projection.final_x = base_x;
        projection.final_y = base_y;
        projection.observation_age_seconds = static_cast<float>(std::clamp(
            std::chrono::duration<double>(control_at - frame.captured_at).count(),
            0.0, static_cast<double>(kMaxObservationAgeSeconds)));
        const float box_diagonal = std::hypot(
            track.x2 - track.x1, track.y2 - track.y1);
        // prediction 的进入、延迟向量变化和退出都复用同一偏移限速器。
        // 退出时目标不是基础点，而是当前延迟补偿点；这样停止或相机反馈
        // 低谷不会把已经公开的提前量一帧清零，最终点只会按已验证的最大
        // 目标对角线/秒回收。该状态只改变最终点，不回写基础轨迹。
        const auto slew_prediction_offset = [&](float target_offset_x,
                                                  float target_offset_y) {
            aim::detail::slew_prediction_offset(
                target_offset_x, target_offset_y,
                projection.delay_x, projection.delay_y,
                box_diagonal, config.max_prediction_lead_percent,
                kPredictionOffsetMaximumSlewDiagonalsPerSecond,
                track.prediction_dt,
                prediction_offset_x, prediction_offset_y);
            projection.final_x = base_x + prediction_offset_x;
            projection.final_y = base_y + prediction_offset_y;
        };
        // 独立预测仍使用配置的物理时域；可选延迟补偿不拥有预测资格。
        if (frame_prediction_enabled &&
            track.state == TrackState::CONFIRMED && !track.predicted) {
            const float requested_delay_seconds =
                projection.observation_age_seconds +
                config.control_delay_ms / 1000.0f;
            const float horizontal_maximum_seconds =
                kGeometricProjectionMaximumSeconds;
            const float vertical_maximum_seconds =
                kGeometricProjectionMaximumSeconds;
            projection.delay_seconds_x = std::clamp(
                requested_delay_seconds, 0.0f,
                std::min(config.max_delay_compensation_ms / 1000.0f,
                         horizontal_maximum_seconds));
            projection.delay_seconds_y = std::clamp(
                requested_delay_seconds, 0.0f,
                std::min(config.max_delay_compensation_ms / 1000.0f,
                         vertical_maximum_seconds));
            projection.delay_x = track.vx * projection.delay_seconds_x;
            projection.delay_y = track.vy * projection.delay_seconds_y;
            if (controller_track_id == track.id) {
                const auto pending =
                    execution_command_inventory(frame, control_at);
                projection.delay_x -= pending.net_x *
                    kControllerPendingCommandResponse /
                    config.counts_per_pixel_x /
                    frame.source_pixels_per_roi_pixel_x;
                projection.delay_y -= pending.net_y *
                    kControllerPendingCommandResponse /
                    config.counts_per_pixel_y /
                    frame.source_pixels_per_roi_pixel_y;
            }
            // 延迟补偿只投影控制点，不修改原始框和关联状态。距离门禁按当前
            // 目标尺度归一化，速度尖峰不能生成无界物理输入。
            clamp_vector(
                projection.delay_x, projection.delay_y,
                box_diagonal *
                    config.max_delay_compensation_percent / 100.0f);
            projection.delay_active =
                (projection.delay_seconds_x > 0.0f ||
                 projection.delay_seconds_y > 0.0f) &&
                std::hypot(projection.delay_x, projection.delay_y) > 0.0f;
            projection.delay_compensated_x = base_x + projection.delay_x;
            projection.delay_compensated_y = base_y + projection.delay_y;
            projection.final_x = projection.delay_compensated_x;
            projection.final_y = projection.delay_compensated_y;
        }
        // 单一 tracking 已消费真实延迟和在途库存。预测层只提供独立前探；
        // 保留原预测时域，公开 delay 点表示本层实际施加的零位移。
        if (frame_prediction_enabled) {
            projection.delay_x = 0.0f;
            projection.delay_y = 0.0f;
            projection.delay_compensated_x = base_x;
            projection.delay_compensated_y = base_y;
            projection.final_x = base_x;
            projection.final_y = base_y;
            projection.delay_active = false;
        }
        if (lead_track_id != track.id) {
            lead_track_id = track.id;
            prediction_forecast_applied = false;
            lead_active = false;
            lead_axis_active_x = false;
            lead_axis_active_y = false;
            lead_ever_activated = false;
            lead_rearm_ready = true;
            prediction_pullback_hold_x = false;
            prediction_pullback_hold_y = false;
            prediction_pullback_direction_x = 0.0f;
            prediction_pullback_direction_y = 0.0f;
            prediction_pullback_hold_time_x = 0.0f;
            prediction_pullback_hold_time_y = 0.0f;
            lead_timing.reset();
            lead_direction_x = 0.0f;
            lead_direction_y = 0.0f;
            delay_lead_scale = 0.0f;
            prediction_world_velocity_x = 0.0f;
            prediction_world_velocity_y = 0.0f;
            prediction_motion_candidate_x_seconds = 0.0f;
            prediction_motion_candidate_y_seconds = 0.0f;
            prediction_candidate_low_motion_x_frames = 0;
            prediction_candidate_low_motion_y_frames = 0;
            prediction_external_motion_evidence_x = false;
            prediction_world_interval_evidence = {};
            prediction_world_interval_position = 0.0f;
            prediction_world_interval_velocity = 0.0f;
            prediction_external_motion_evidence_y = false;
            prediction_offset_x = 0.0f;
            prediction_offset_y = 0.0f;
            prediction_low_motion_x_frames = 0;
            prediction_low_motion_y_frames = 0;
        }
        if (!frame_prediction_enabled) {
            // 不消费旧世界速度；公开出口仍将上一偏移按原slew撤向基础点。
            if (prediction_source_gap_preserved) return projection;
            prediction_forecast_applied = false;
            lead_active = false;
            lead_axis_active_x = false;
            lead_axis_active_y = false;
            // 首次/重入身份由 prepare_prediction_policy 的真实生命周期维护。
            lead_rearm_ready = true;
            prediction_pullback_hold_x = false;
            prediction_pullback_hold_y = false;
            prediction_pullback_direction_x = 0.0f;
            prediction_pullback_direction_y = 0.0f;
            prediction_pullback_hold_time_x = 0.0f;
            prediction_pullback_hold_time_y = 0.0f;
            lead_timing.reset();
            delay_lead_scale = 0.0f;
            prediction_world_velocity_x = 0.0f;
            prediction_world_velocity_y = 0.0f;
            prediction_motion_candidate_x_seconds = 0.0f;
            prediction_motion_candidate_y_seconds = 0.0f;
            prediction_candidate_low_motion_x_frames = 0;
            prediction_candidate_low_motion_y_frames = 0;
            prediction_external_motion_evidence_x = false;
            prediction_world_interval_evidence = {};
            prediction_world_interval_position = 0.0f;
            prediction_world_interval_velocity = 0.0f;
            prediction_external_motion_evidence_y = false;
            prediction_offset_x = 0.0f;
            prediction_offset_y = 0.0f;
            prediction_low_motion_x_frames = 0;
            prediction_low_motion_y_frames = 0;
            return projection;
        }
        if (config.enable_delay_compensation && !frame.lock_active) {
            // 松开锁定后 Runtime 不发送物理输出；prediction 的逐轴反拉保持
            // 也必须在此清空，避免下一次按住时继承上一次移动方向。
            prediction_forecast_applied = false;
            lead_active = false;
            lead_axis_active_x = false;
            lead_axis_active_y = false;
            lead_ever_activated = false;
            lead_rearm_ready = true;
            prediction_pullback_hold_x = false;
            prediction_pullback_hold_y = false;
            prediction_pullback_direction_x = 0.0f;
            prediction_pullback_direction_y = 0.0f;
            prediction_pullback_hold_time_x = 0.0f;
            prediction_pullback_hold_time_y = 0.0f;
            lead_timing.reset();
            lead_direction_x = 0.0f;
            lead_direction_y = 0.0f;
            delay_lead_scale = 0.0f;
            prediction_world_velocity_x = 0.0f;
            prediction_world_velocity_y = 0.0f;
            prediction_motion_candidate_x_seconds = 0.0f;
            prediction_motion_candidate_y_seconds = 0.0f;
            prediction_candidate_low_motion_x_frames = 0;
            prediction_candidate_low_motion_y_frames = 0;
            prediction_external_motion_evidence_x = false;
            prediction_world_interval_evidence = {};
            prediction_world_interval_position = 0.0f;
            prediction_world_interval_velocity = 0.0f;
            prediction_external_motion_evidence_y = false;
            prediction_offset_x = 0.0f;
            prediction_offset_y = 0.0f;
            prediction_low_motion_x_frames = 0;
            prediction_low_motion_y_frames = 0;
            return projection;
        }

        if (config.control_delay_ms > 0.0f && !track.predicted) {
            // 真实失败 Run 证明：延迟向量长度会被 prediction 命令造成的镜头
            // 反馈从 P50 2.878 px 放大到 8.099 px，再乘固定倍率会构成正反馈。
            // 因此延迟点只是叠加起点；额外位移由独立世界运动速度在 1.5 个
            // 控制延迟时域内积分，不会再反读 prediction 放大后的延迟向量。
            // 瞬时延迟向量恰好为零时仍属于同一模式，不能因此清空逐轴反拉
            // 保持并退回无延迟状态机。
            const auto [world_velocity_x, world_velocity_y] =
                stable_prediction_world_velocity(frame, track);
            const float world_velocity_magnitude = std::hypot(
                world_velocity_x, world_velocity_y);
            const float horizon_seconds =
                std::min(projection.delay_seconds_y,
                         kGeometricProjectionMaximumSeconds) *
                kPredictionAdditionalHorizonScale;
            const float activation_distance_x = std::max(
                {0.25f, config.deadzone_pixels * 0.50f /
                            frame.source_pixels_per_roi_pixel_x,
                 0.50f /
                     (config.counts_per_pixel_x *
                      frame.source_pixels_per_roi_pixel_x)});
            const float activation_distance_y = std::max(
                {0.25f, config.deadzone_pixels * 0.50f /
                            frame.source_pixels_per_roi_pixel_y,
                 0.50f /
                     (config.counts_per_pixel_y *
                      frame.source_pixels_per_roi_pixel_y)});
            const float desired_lead_x = world_velocity_x * horizon_seconds;
            const float desired_lead_y = world_velocity_y * horizon_seconds;
            const float forecast_limit_percent = std::min(
                config.max_prediction_lead_percent,
                config.max_delay_compensation_percent *
                    kPredictionAdditionalHorizonScale);
            const float reverse_takeover_distance = std::max(
                config.deadzone_pixels * 2.0f,
                box_diagonal * forecast_limit_percent / 100.0f);
            const auto update_pullback_hold = [&](
                    float world_velocity, float base_error,
                    float hold_direction, bool& hold,
                    float& hold_time, bool allow_timeout) {
                if (!hold) {
                    hold_time = 0.0f;
                    return;
                }
                hold_time += track.prediction_dt;
                if (hold_direction * world_velocity < 0.0f &&
                    -base_error * hold_direction >=
                        reverse_takeover_distance) {
                    hold = false;
                    hold_time = 0.0f;
                    return;
                }
                // Y 轴保持只覆盖有界相机反馈低谷；同一状态达到真实时间上限
                // 后释放逐轴停发，避免固定速度分类让正确高度纠偏永久饿死。
                if (allow_timeout &&
                    hold_time >= kPredictionPullbackHoldTimeoutSeconds) {
                    hold = false;
                    hold_time = 0.0f;
                }
            };
            update_pullback_hold(
                world_velocity_x, base_x - frame.control_center_x,
                prediction_pullback_direction_x,
                prediction_pullback_hold_x,
                prediction_pullback_hold_time_x,
                false);
            update_pullback_hold(
                world_velocity_y, base_y - frame.control_center_y,
                prediction_pullback_direction_y,
                prediction_pullback_hold_y,
                prediction_pullback_hold_time_y,
                true);
            // 二维 prediction 可能仍因垂直姿态保持 active，但水平世界状态
            // 已先衰减到门槛以下。每轴必须在自己的前探消失时保存方向，
            // 不能等两个轴同时归零，否则垂直 lead 会掩盖水平拉回。
            if (lead_active && lead_axis_active_x &&
                std::fabs(desired_lead_x) <= activation_distance_x &&
                std::fabs(lead_direction_x) > 0.001f) {
                prediction_pullback_hold_x = true;
                prediction_pullback_direction_x =
                    std::copysign(1.0f, lead_direction_x);
                prediction_pullback_hold_time_x = 0.0f;
            }
            if (lead_active && lead_axis_active_y &&
                std::fabs(desired_lead_y) <= activation_distance_y &&
                std::fabs(lead_direction_y) > 0.001f) {
                prediction_pullback_hold_y = true;
                prediction_pullback_direction_y =
                    std::copysign(1.0f, lead_direction_y);
                prediction_pullback_hold_time_y = 0.0f;
            }
            if ((std::fabs(desired_lead_x) <= activation_distance_x &&
                 std::fabs(desired_lead_y) <= activation_distance_y) ||
                world_velocity_magnitude <= 0.0f) {
                // 已经形成提前后，低运动释放不能立刻回到基础点发送反向命令；
                // 先把公开偏移平滑回收到当前延迟点，等待真实反向或锁定结束，
                // 切断“提前—复位—再预测”的可见跳变。X 轴保持仍由后续反拉
                // 门禁保护，Y 轴允许原有超时释放高度误差。
                if (lead_active && std::fabs(lead_direction_x) > 0.001f) {
                    prediction_pullback_hold_x = true;
                    prediction_pullback_direction_x =
                        std::copysign(1.0f, lead_direction_x);
                    prediction_pullback_hold_time_x = 0.0f;
                }
                if (lead_active && lead_axis_active_y &&
                    std::fabs(lead_direction_y) > 0.001f) {
                    prediction_pullback_hold_y = true;
                    prediction_pullback_direction_y =
                        std::copysign(1.0f, lead_direction_y);
                    prediction_pullback_hold_time_y = 0.0f;
                }
                if (lead_active && prediction_forecast_applied) {
                    slew_prediction_offset(
                        projection.delay_x, projection.delay_y);
                    const float remaining_lead_x =
                        prediction_offset_x - projection.delay_x;
                    const float remaining_lead_y =
                        prediction_offset_y - projection.delay_y;
                    if (std::hypot(
                            remaining_lead_x, remaining_lead_y) > 0.001f) {
                        lead_axis_active_x =
                            std::fabs(remaining_lead_x) > activation_distance_x;
                        lead_axis_active_y =
                            std::fabs(remaining_lead_y) > activation_distance_y;
                        projection.active = true;
                        lead_timing.delay_candidate.reset();
                        delay_lead_scale = 0.0f;
                        return projection;
                    }
                }
                prediction_forecast_applied = false;
            lead_active = false;
                lead_axis_active_x = false;
                lead_axis_active_y = false;
                lead_timing.delay_candidate.reset();
                delay_lead_scale = 0.0f;
                prediction_offset_x = 0.0f;
                prediction_offset_y = 0.0f;
                return projection;
            }
            const bool opposite_world_direction =
                lead_active &&
                lead_direction_x * world_velocity_x +
                    lead_direction_y * world_velocity_y <= 0.0f;
            if (opposite_world_direction) {
                const bool reverse_takeover_x =
                    std::fabs(lead_direction_x) > 0.001f &&
                    lead_direction_x * world_velocity_x < 0.0f &&
                    lead_direction_x * track.vx < 0.0f &&
                    -(base_x - frame.control_center_x) * lead_direction_x >=
                        reverse_takeover_distance;
                const bool reverse_takeover_y =
                    lead_axis_active_y &&
                    std::fabs(lead_direction_y) > 0.001f &&
                    lead_direction_y * world_velocity_y < 0.0f &&
                    lead_direction_y * track.vy < 0.0f &&
                    -(base_y - frame.control_center_y) * lead_direction_y >=
                        reverse_takeover_distance;
                // 闭环相机反馈会让世界速度观察器短时反号。基础点尚未沿
                // 旧方向反侧越过接管距离时，这不是人物真实反向：保留上个
                // 有界预测偏移，并由反拉门禁停发相反命令。否则每次伪反向
                // 都会把偏移瞬时清零，形成约二十至三十帧的周期性抖动。
                if (!reverse_takeover_x && !reverse_takeover_y) {
                    if (std::fabs(lead_direction_x) > 0.001f) {
                        prediction_pullback_hold_x = true;
                        prediction_pullback_direction_x =
                            std::copysign(1.0f, lead_direction_x);
                        prediction_pullback_hold_time_x = 0.0f;
                    }
                    if (lead_axis_active_y &&
                        std::fabs(lead_direction_y) > 0.001f) {
                        prediction_pullback_hold_y = true;
                        prediction_pullback_direction_y =
                            std::copysign(1.0f, lead_direction_y);
                        prediction_pullback_hold_time_y = 0.0f;
                    }
                    float held_lead_x =
                        prediction_offset_x - projection.delay_x;
                    float held_lead_y =
                        prediction_offset_y - projection.delay_y;
                    clamp_vector(
                        held_lead_x, held_lead_y,
                        box_diagonal *
                            config.max_prediction_lead_percent / 100.0f);
                    prediction_offset_x = projection.delay_x + held_lead_x;
                    prediction_offset_y = projection.delay_y + held_lead_y;
                    projection.final_x = base_x + prediction_offset_x;
                    projection.final_y = base_y + prediction_offset_y;
                    projection.active = true;
                    return projection;
                }
                // 确认某一轴真实接管后，其他轴仍保留旧方向的反拉保护，
                // 下一帧再由新世界方向建立新的预测偏移。
                if (std::fabs(lead_direction_x) > 0.001f &&
                    !reverse_takeover_x) {
                    prediction_pullback_hold_x = true;
                    prediction_pullback_direction_x =
                        std::copysign(1.0f, lead_direction_x);
                    prediction_pullback_hold_time_x = 0.0f;
                }
                if (lead_axis_active_y &&
                    std::fabs(lead_direction_y) > 0.001f &&
                    !reverse_takeover_y) {
                    prediction_pullback_hold_y = true;
                    prediction_pullback_direction_y =
                        std::copysign(1.0f, lead_direction_y);
                    prediction_pullback_hold_time_y = 0.0f;
                }
                prediction_forecast_applied = false;
            lead_active = false;
                lead_axis_active_x = false;
                lead_axis_active_y = false;
                lead_timing.delay_candidate.reset();
                delay_lead_scale = 0.0f;
                prediction_offset_x = 0.0f;
                prediction_offset_y = 0.0f;
                return projection;
            }
            if (!lead_active) {
                if (lead_ever_activated) {
                    // 首个满足全部 predicate 的样本是时间锚；同一生命周期
                    // 的重入从该样本起经过 40 ms 才激活。几何资格仍由稳定
                    // 世界速度决定；连续方向取上一控制周期缓存的、按当时有效
                    // 命令补偿后的外部运动测量，避免低通世界速度在人物已经
                    // 反向后把两侧样本拼成同一候选。
                    const bool candidate_ready =
                        lead_timing.delay_candidate.
                        observe_qualifying_sample(
                            frame.captured_at,
                            kPredictionLeadReentryDuration,
                            std::fabs(desired_lead_x) >
                                    activation_distance_x
                                ? prediction_axis_measurement_x : 0.0f,
                            std::fabs(desired_lead_y) >
                                    activation_distance_y
                                ? prediction_y_measurement : 0.0f);
                    if (!candidate_ready) {
                        return projection;
                    }
                }
                lead_active = true;
                lead_ever_activated = true;
                lead_timing.delay_candidate.reset();
            }
            lead_direction_x = world_velocity_x / world_velocity_magnitude;
            lead_direction_y = world_velocity_y / world_velocity_magnitude;
            delay_lead_scale = std::min(
                1.0f, delay_lead_scale +
                    kPredictionLeadRampPerSecond * track.prediction_dt);
            // Qualification does not authorize a larger historical amplitude than
            // the current independent interval estimate supports. Preserve onset/ramp.
            const float current_supported_velocity_x = std::copysign(
                std::min(std::fabs(world_velocity_x),
                    std::max(0.0f, std::copysign(1.0f, world_velocity_x) *
                        prediction_world_interval_velocity)), world_velocity_x);
            float forecast_x = current_supported_velocity_x * horizon_seconds *
                delay_lead_scale;
            float forecast_y = world_velocity_y * horizon_seconds *
                delay_lead_scale;
            // 额外预测时域为基础延迟时域的 1.5 倍，因此先单独限制真正的
            // 世界运动前探。后续若延迟补偿沿世界运动反方向，只允许 prediction
            // 抵消该轴向反向分量；不能把这部分抵消误算成额外预测时域。
            clamp_vector(
                forecast_x, forecast_y,
                box_diagonal * forecast_limit_percent / 100.0f);
            // 渐入初期的亚量化提前量既不会形成可感知控制效果，又可能在准星
            // 附近把最终点推过零点。内部渐入状态继续累积，但只有实际向量
            // 达到同一激活门槛后才公开为最终点，避免停止阶段的微小再次前探。
            if (std::fabs(forecast_x) < activation_distance_x) {
                forecast_x = 0.0f;
            }
            if (std::fabs(forecast_y) < activation_distance_y) {
                forecast_y = 0.0f;
            }
            if (forecast_x == 0.0f && forecast_y == 0.0f) {
                lead_axis_active_x = false;
                lead_axis_active_y = false;
                if (prediction_forecast_applied) {
                    slew_prediction_offset(projection.delay_x, projection.delay_y);
                    projection.active = std::hypot(prediction_offset_x - projection.delay_x,
                        prediction_offset_y - projection.delay_y) > 0.001f;
                    if (!projection.active) prediction_forecast_applied = false;
                }
                return projection;
            }
            lead_axis_active_x = std::fabs(forecast_x) > activation_distance_x;
            lead_axis_active_y = std::fabs(forecast_y) > activation_distance_y;
            // 真机 MoveLeft Run 20260809-225041 中，世界前探 P50 为向左
            // 3.11 px，但屏幕相对速度生成的延迟补偿 P50 为向右 2.45 px；
            // 99.32% 的有效帧发生抵消，最终点 P50 只剩 0.37 count，肉眼等同
            // 没有预测。prediction 仍从延迟点叠加，但必须先吃掉延迟向量在
            // 世界运动反方向上的投影，再把独立世界运动前探完整留在基础点前方。
            // 同向和正交延迟分量保持原样，基础点、轨迹与基础控制器均不回写。
            // 鼠标按轴量化，水平追踪中少量垂直姿态噪声不能把水平抵消量旋转到
            // 另一轴。只在该轴的延迟分量与世界前探确实反向时逐轴抵消；同向轴
            // 和没有有效前探的轴完全不动。
            const float opposing_delay_x =
                projection.delay_x * forecast_x < 0.0f
                ? -projection.delay_x : 0.0f;
            const float opposing_delay_y =
                projection.delay_y * forecast_y < 0.0f
                ? -projection.delay_y : 0.0f;
            float lead_x = forecast_x + opposing_delay_x;
            float lead_y = forecast_y + opposing_delay_y;
            // 公有 lead 表示“延迟点到最终点”的完整位移，因此抵消量加入后仍须
            // 服从用户配置的 prediction 总几何上限。默认 35% 足以容纳最多
            // 15% 的反向延迟抵消和 7.5% 的额外前探，但异常配置也不能越界。
            clamp_vector(
                lead_x, lead_y,
                box_diagonal * config.max_prediction_lead_percent / 100.0f);
            // 延迟抵消后才得到真正送入控制器的最终预测点。把它转换为相对
            // 基础点的独立偏移并按秒限速：基础点仍严格锁在身体框内，预测偏移
            // 可以越过框边界；NDI 突发交付、延迟向量变化和几何上限切入都不能
            // 再让最终点一帧跳到另一位置。
            const float target_offset_x = projection.delay_x + lead_x;
            const float target_offset_y = projection.delay_y + lead_y;
            slew_prediction_offset(target_offset_x, target_offset_y);
            prediction_forecast_applied = true;
            projection.active = true;
            return projection;
        }

        // 零配置时域保留原有的准星闭环迟滞语义；正时域已走独立世界预测。
        lead_timing.delay_candidate.reset();
        delay_lead_scale = 0.0f;
        prediction_pullback_hold_x = false;
        prediction_pullback_hold_y = false;
        lead_axis_active_x = false;
        lead_axis_active_y = false;
        prediction_pullback_direction_x = 0.0f;
        prediction_pullback_direction_y = 0.0f;
        prediction_pullback_hold_time_x = 0.0f;
        prediction_pullback_hold_time_y = 0.0f;
        prediction_forecast_applied = false;
        prediction_offset_x = 0.0f;
        prediction_offset_y = 0.0f;
        const float error_x =
            projection.delay_compensated_x - frame.control_center_x;
        const float error_y =
            projection.delay_compensated_y - frame.control_center_y;
        // 无延迟分支的状态门统一在主机完整 FOV 像素空间计算；否则 X/Y
        // 非等比 ROI 会改变向量长度、夹角、主轴和框对角线，进而把同一源
        // 轨迹分成不同 prediction 状态。最终公开点再逐轴换回 ROI 坐标。
        const float source_error_x =
            error_x * frame.source_pixels_per_roi_pixel_x;
        const float source_error_y =
            error_y * frame.source_pixels_per_roi_pixel_y;
        float prediction_velocity_x = track.vx;
        if (!config.enable_delay_compensation || config.control_delay_ms <= 0.0f) {
            const auto background_pair = prediction_background_pair_x(frame, track);
            if (background_pair.valid) {
                prediction_velocity_x = background_pair.world_velocity_roi;
            }
        }
        const float source_velocity_x =
            prediction_velocity_x * frame.source_pixels_per_roi_pixel_x;
        // 当前仅有独立 X 背景；Y 保留基础反馈，不以相机相对速度前探。
        const float source_velocity_y = 0.0f;
        const float source_error_magnitude =
            std::hypot(source_error_x, source_error_y);
        const float source_velocity_magnitude =
            std::hypot(source_velocity_x, source_velocity_y);
        const float source_alignment =
            source_error_x * source_velocity_x +
            source_error_y * source_velocity_y;
        const float source_box_diagonal = std::hypot(
            (track.x2 - track.x1) * frame.source_pixels_per_roi_pixel_x,
            (track.y2 - track.y1) * frame.source_pixels_per_roi_pixel_y);
        const float velocity_epsilon =
            std::numeric_limits<float>::epsilon();
        const float longitudinal_error =
            source_velocity_magnitude > velocity_epsilon
            ? std::fabs(source_alignment) / source_velocity_magnitude : 0.0f;
        const float enter_distance = std::max(
            config.deadzone_pixels * 2.0f, source_box_diagonal * 0.12f);
        const float exit_distance = std::max(
            config.deadzone_pixels, source_box_diagonal * 0.05f);
        const bool horizontal_motion_dominates =
            std::fabs(source_velocity_x) >= std::fabs(source_velocity_y);
        const float minimum_displacement_ratio = config.deadzone_pixels /
            std::max(
                1.0f,
                (horizontal_motion_dominates
                     ? frame.source_pixels_per_roi_pixel_x *
                           static_cast<float>(frame.roi_width)
                     : frame.source_pixels_per_roi_pixel_y *
                           static_cast<float>(frame.roi_height)));
        const bool motion_established = axis_motion_is_consistent_for(
            track, !horizontal_motion_dominates,
            0.0f,
            minimum_displacement_ratio);
        const bool moving_away =
            source_velocity_magnitude > velocity_epsilon &&
            source_alignment > 0.0f && motion_established;
        const bool velocity_reversed = lead_active &&
            lead_direction_x * source_velocity_x +
                lead_direction_y * source_velocity_y <= 0.0f;
        const float lead_axis_error =
            std::fabs(source_error_x * lead_direction_x +
                      source_error_y * lead_direction_y);

        if (lead_active) {
            if (!moving_away || velocity_reversed ||
                source_error_magnitude <= exit_distance) {
                prediction_forecast_applied = false;
            lead_active = false;
                lead_axis_active_x = false;
                lead_axis_active_y = false;
                lead_rearm_ready = false;
                lead_timing.reset_no_delay();
            }
        } else {
            // 准星移动会反向改变目标的屏幕速度。预测退出后若立即按该相对
            // 速度重新前探，会形成“越过目标→反拉→归位→再次前探”的极限环。
            // 只有基础点沿原预测方向连续回到中心小范围后才重新武装。
            if (!lead_rearm_ready) {
                // 只判断上一预测方向上的归位；身体默认瞄点在正交方向的
                // 天然偏移不能永久阻塞水平预测恢复。
                if (!track.predicted &&
                    lead_axis_error <= exit_distance) {
                    if (lead_timing.no_delay_centered.
                            observe_qualifying_sample(
                            frame.captured_at,
                            kPredictionLeadRearmCenteredDuration)) {
                        lead_rearm_ready = true;
                        lead_timing.no_delay_centered.reset();
                    }
                } else {
                    lead_timing.no_delay_centered.reset();
                }
            }
            if (lead_rearm_ready && !track.predicted && moving_away &&
                longitudinal_error >= enter_distance) {
                bool activation_ready = !lead_ever_activated;
                if (lead_ever_activated) {
                    activation_ready =
                        lead_timing.no_delay_candidate.
                            observe_qualifying_sample(
                            frame.captured_at,
                            kPredictionLeadReentryDuration,
                            horizontal_motion_dominates
                                ? source_velocity_x : 0.0f,
                            horizontal_motion_dominates
                                ? 0.0f : source_velocity_y);
                }
                if (activation_ready) {
                    lead_active = true;
                    lead_ever_activated = true;
                    lead_timing.reset_no_delay();
                }
            } else {
                lead_timing.no_delay_candidate.reset();
            }
        }
        if (!lead_active) return projection;

        lead_direction_x = source_velocity_x / source_velocity_magnitude;
        lead_direction_y = source_velocity_y / source_velocity_magnitude;
        const float lead_gain = track.predicted
            ? config.predicted_gain : 1.0f;
        float source_lead_x = source_velocity_x *
            projection.observation_age_seconds * lead_gain;
        float source_lead_y = source_velocity_y *
            projection.observation_age_seconds * lead_gain;
        // 用户只需要控制一个与目标尺度归一化的最远提前距离。高速、低速
        // 或加速度变化都不能绕过该向量硬门禁生成大范围提前点。
        clamp_vector(
            source_lead_x, source_lead_y,
            source_box_diagonal *
                config.max_prediction_lead_percent / 100.0f);
        // 基础追踪点必须锁在模型框内；预测提前点允许越过框边界，否则高速
        // 目标只能追到当前观测位置，失去提前量的意义。
        projection.final_x = projection.delay_compensated_x +
            source_lead_x / frame.source_pixels_per_roi_pixel_x;
        projection.final_y = projection.delay_compensated_y +
            source_lead_y / frame.source_pixels_per_roi_pixel_y;
        projection.active = true;
        // 普通预测也提交实际公开前探，供调用层区分有效预测与未授权偏移。
        // 零时域不伪造提前；非有限值不构成已应用的预测证据。
        const float applied_offset_x = projection.final_x - projection.base_x;
        const float applied_offset_y = projection.final_y - projection.base_y;
        prediction_forecast_applied = std::isfinite(applied_offset_x) &&
            std::isfinite(applied_offset_y) &&
            std::hypot(applied_offset_x, applied_offset_y) > 0.001f;
        return projection;
    }

    // 本帧只读输入；所有世界观测状态仍由原 Impl 成员唯一拥有。
    struct TrackingWorldObservationContext final {
        float controller_dt;
        float current_common_motion_x;
        float current_common_consistency;
        float delayed_command_x;
        float tracking_plant_pixels_per_count_x;
    };

    static AimBackgroundMotionUse paired_background_use_x(
            const AimFrame& frame, const Track& track) noexcept {
        const auto& background = frame.background_motion_x;
            if (background.status == AimBackgroundMotionStatus::MISSING) {
                return AimBackgroundMotionUse::MISSING;
            } else if (background.status != AimBackgroundMotionStatus::VALID ||
                       !std::isfinite(background.dx_roi_pixels) ||
                       !std::isfinite(background.min_response) ||
                       !std::isfinite(background.disagreement_roi_pixels) ||
                       !std::isfinite(background.dx_roi_pixels *
                           frame.source_pixels_per_roi_pixel_x) ||
                       background.min_response < 0.0f ||
                       background.disagreement_roi_pixels < 0.0f ||
                       background.usable_patch_count < 2 ||
                       background.observation_epoch == 0) {
                return AimBackgroundMotionUse::INVALID;
            } else if (!track.raw_observation_pair_valid) {
                return AimBackgroundMotionUse::SEMANTICS_MISMATCH;
            } else if (background.sequence != frame.sequence ||
                       background.previous_sequence != track.raw_previous_sequence ||
                       background.captured_at != frame.captured_at ||
                       background.previous_captured_at != track.raw_previous_at ||
                       background.previous_captured_at >= background.captured_at ||
                       background.previous_sequence >= background.sequence ||
                       background.observation_epoch != frame.observation_epoch ||
                       background.observation_epoch != track.raw_previous_epoch) {
                return AimBackgroundMotionUse::PAIR_MISMATCH;
            } else {
                return AimBackgroundMotionUse::CONSUMED;
            }
    }

    void update_tracking_world_observation_x(
            const AimFrame& frame, const Track& track,
            const TrackingWorldObservationContext& context,
            AimControlDiagnostics& diagnostics) noexcept {
        const float controller_dt = context.controller_dt;
        const float model_observer_dt = track.raw_observation_pair_valid && frame.captured_at > track.raw_previous_at
            ? std::chrono::duration<float>(frame.captured_at - track.raw_previous_at).count()
            : controller_dt;
        const float current_common_motion_x = context.current_common_motion_x;
        const float current_common_consistency = context.current_common_consistency;
        const auto external_delay = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<float>(config.control_delay_ms / 1000.0f));
        const auto external_pair = track.raw_observation_pair_valid
            ? external_motion_issued_sum(frame.external_motion,
                track.raw_previous_at - external_delay, frame.captured_at - external_delay)
            : std::optional<std::pair<double, double>>{std::pair{0.0, 0.0}};
        // 不完整外部区间不更新模型；实测背景已包含所有相机运动，可以独立消费。
        if (!external_pair && paired_background_use_x(frame, track) != AimBackgroundMotionUse::CONSUMED) return;
        const float external_x = external_pair ? static_cast<float>(external_pair->first) : 0.0f;
        const float delayed_command_x = external_x + source_pair_command_sum_x(frame, track,
            config.control_delay_ms, issued_commands, issued_command_next,
            issued_command_count, zero_anchor_history).value_or(
                delayed_issued_command(frame.captured_at).first);
        const float tracking_plant_pixels_per_count_x = context.tracking_plant_pixels_per_count_x;
        if (frame.lock_active) {
            float modelled_camera_motion_x =
                -delayed_command_x * tracking_plant_pixels_per_count_x;
            const auto& background = frame.background_motion_x;
            auto& use = diagnostics.background_motion_use_x;
            use = paired_background_use_x(frame, track);
            if (use == AimBackgroundMotionUse::CONSUMED) {
                modelled_camera_motion_x = background.dx_roi_pixels *
                    frame.source_pixels_per_roi_pixel_x;
            }
            const float raw_shape_motion_x = std::fabs(
                track.horizontal_raw_right_motion_x - track.horizontal_raw_left_motion_x);
            const float raw_common_magnitude_x = std::fabs(common_edge_motion(
                track.horizontal_raw_left_motion_x, track.horizontal_raw_right_motion_x));
            const float raw_geometry_total_x = raw_common_magnitude_x + raw_shape_motion_x;
            const float model_geometry_consistency_x = current_common_consistency;
            const bool valid_model_source_pair_x =
                track.raw_observation_pair_valid &&
                track.raw_previous_epoch == frame.observation_epoch &&
                frame.captured_at > track.raw_previous_at;
            // 目标形变约束相对位移，不缩放同源帧对的自身相机模型。
            const float model_camera_evidence_weight = valid_model_source_pair_x
                ? 1.0f : std::sqrt(std::sqrt(model_geometry_consistency_x));
            // 同帧对实测camera是坐标平移，不能再按目标形变缩小位移；
            // 否则共同相机运动会残留为虚假的世界运动；合法模型帧对同样完整平移。
            float camera_motion_evidence_weight =
                use == AimBackgroundMotionUse::CONSUMED
                ? 1.0f : model_camera_evidence_weight;
            // 独立背景下用双边中心位移分离对称形变，不能让旧先验在
            // 宽度区间内自保，否则目标停止后仍可能保留虚假的世界运动。
            // 模型回退仍按原边缘区间约束先验；中心观测不证明单边遮挡
            // 是真实平移，位置锚点和下游方向资格继续承担各自职责。
            // 只用于 observer 测量，不改变位置/相位使用的共同边位移。
            // 有效背景与 raw 位移属于同一观测帧对，速度估计按该帧对的
            // 时间推进。控制步时长仍由下游 PI、M 和输出独立使用。
            float observer_dt = use == AimBackgroundMotionUse::CONSUMED
                ? std::chrono::duration<float>(
                      background.captured_at - background.previous_captured_at).count()
                : model_observer_dt;
            const auto measure_camera = [&](float camera_motion_x, float dt) {
                float observer_common_motion_x = current_common_motion_x;
                if (use == AimBackgroundMotionUse::CONSUMED || valid_model_source_pair_x) {
                    const float raw_left_motion_x =
                        track.horizontal_raw_left_motion_x *
                            frame.source_pixels_per_roi_pixel_x;
                    const float raw_right_motion_x =
                        track.horizontal_raw_right_motion_x *
                            frame.source_pixels_per_roi_pixel_x;
                    const float prior_relative_motion_x =
                        tracking_plant_pixels_per_count_x * dt *
                            tracking_target_velocity_counts_per_second_x +
                        camera_motion_x * camera_motion_evidence_weight;
                    observer_common_motion_x = use == AimBackgroundMotionUse::CONSUMED
                        ? 0.5f * raw_left_motion_x + 0.5f * raw_right_motion_x
                        : std::clamp(prior_relative_motion_x,
                            std::min(raw_left_motion_x, raw_right_motion_x),
                            std::max(raw_left_motion_x, raw_right_motion_x));
                }
                return (observer_common_motion_x -
                        camera_motion_x * camera_motion_evidence_weight) /
                    tracking_plant_pixels_per_count_x / dt;
            };
            float target_velocity_measurement_counts_per_second_x =
                measure_camera(modelled_camera_motion_x, observer_dt);
            float target_motion_alpha = observer_dt /
                (kTrackingTargetMotionFilterTimeSeconds + observer_dt);
            // 仅在原模型假设下用同源零位移重锚，不授予独立世界预测资格。
            const bool zero_model_interval = source_pair_has_proven_zero_commands(
                frame, track, config.control_delay_ms, issued_commands,
                issued_command_next, issued_command_count, zero_anchor_history) &&
                external_motion_issued_proven_zero_x(frame.external_motion,
                    track.raw_previous_at - external_delay, frame.captured_at - external_delay);
            // 验证与提交共用同一候选计算；独立来源用双线性，模型回退保留原运算。
            const auto proposed_observer_velocity = [&]() -> double {
                if (!std::isfinite(observer_dt) || observer_dt <= 0.0f ||
                    !std::isfinite(target_velocity_measurement_counts_per_second_x) ||
                    !std::isfinite(tracking_target_velocity_counts_per_second_x)) {
                    return std::numeric_limits<double>::quiet_NaN();
                }
                if (use != AimBackgroundMotionUse::CONSUMED) {
                    if (zero_model_interval) return 0.0;
                    return tracking_target_velocity_counts_per_second_x + target_motion_alpha *
                        (target_velocity_measurement_counts_per_second_x - tracking_target_velocity_counts_per_second_x);
                }
                const bool same_measurement_interval = tracking_previous_velocity_measurement_valid_x &&
                    track.raw_observation_pair_valid &&
                    track.raw_previous_at == tracking_velocity_measurement_source_at_x &&
                    frame.observation_epoch == tracking_velocity_measurement_epoch_x &&
                    track.raw_previous_epoch == frame.observation_epoch &&
                    frame.source_pixels_per_roi_pixel_x == tracking_velocity_measurement_scale_x &&
                    (use == AimBackgroundMotionUse::CONSUMED) == tracking_velocity_measurement_background_x;
                // 只连接同源相邻区间；失去连续性时由当前滤波状态建立新端点，
                // 不重复当前测量，也不把缺测伪造为零速度。
                const double prior_measurement = same_measurement_interval
                    ? tracking_previous_velocity_measurement_x
                    : tracking_target_velocity_counts_per_second_x;
                const double interval_weight = static_cast<double>(observer_dt) /
                    (2.0 * kTrackingTargetMotionFilterTimeSeconds + observer_dt);
                return
                    (1.0 - 2.0 * interval_weight) * tracking_target_velocity_counts_per_second_x +
                    interval_weight * (prior_measurement + target_velocity_measurement_counts_per_second_x);
            };
            const auto valid_observer_velocity = [](double velocity) {
                return std::isfinite(velocity) &&
                    std::fabs(velocity) <= std::numeric_limits<float>::max();
            };
            double proposed_velocity = proposed_observer_velocity();
            // 有限输入仍可能在单位换算或更新时溢出；拒绝该测量并重算原
            // 模型，不能先污染状态再用任意速度上限补救。
            if (use == AimBackgroundMotionUse::CONSUMED &&
                !valid_observer_velocity(proposed_velocity)) {
                tracking_previous_velocity_measurement_valid_x = false;
                use = AimBackgroundMotionUse::INVALID;
                modelled_camera_motion_x =
                    -delayed_command_x * tracking_plant_pixels_per_count_x;
                // 回退必须还原相机、几何权重、时间和更新权重整个元组。
                camera_motion_evidence_weight = model_camera_evidence_weight;
                observer_dt = model_observer_dt;
                target_velocity_measurement_counts_per_second_x =
                    measure_camera(modelled_camera_motion_x, observer_dt);
                target_motion_alpha = observer_dt /
                    (kTrackingTargetMotionFilterTimeSeconds + observer_dt);
                proposed_velocity = proposed_observer_velocity();
            }
            diagnostics.observer_camera_motion_x_source_pixels =
                modelled_camera_motion_x * camera_motion_evidence_weight;
            // 该状态是 tracking 自用维护估计，不是 prediction 的世界来源。
            // delay-on 缺源后仍按同源时刻和既有 raw 几何更新基础模型，
            // 不永久保留最后一帧 BG 速度；预测资格仍由独立配对 BG 决定。
            // noDelay 保持原生命周期；有效零仍作为当前测量消费。
            // 合法跨零区间也提交同一次投影观察，不能计算后又按符号冻结旧状态。
            if (use == AimBackgroundMotionUse::CONSUMED || valid_model_source_pair_x) {
                if (valid_observer_velocity(proposed_velocity)) {
                    tracking_target_velocity_counts_per_second_x = static_cast<float>(proposed_velocity);
                    if (use == AimBackgroundMotionUse::CONSUMED) {
                        tracking_world_motion_observed_x = true;
                        tracking_previous_velocity_measurement_x = target_velocity_measurement_counts_per_second_x;
                        tracking_previous_velocity_measurement_valid_x = true;
                        tracking_velocity_measurement_source_at_x = frame.captured_at;
                        tracking_velocity_measurement_epoch_x = frame.observation_epoch;
                        tracking_velocity_measurement_scale_x = frame.source_pixels_per_roi_pixel_x;
                        tracking_velocity_measurement_background_x = true;
                    } else {
                        tracking_previous_velocity_measurement_valid_x = false;
                    }
                } else {
                    // 未提交的数值候选不能报告为独立来源已消费，也不能污染有限状态。
                    use = AimBackgroundMotionUse::INVALID;
                    tracking_previous_velocity_measurement_valid_x = false;
                }
            } else {
                // 拒绝的形变区间断开输入配对，保留既有滤波输出记忆。
                tracking_previous_velocity_measurement_valid_x = false;
            }
        } else {
            tracking_target_velocity_counts_per_second_x = 0.0f;
        tracking_previous_velocity_measurement_valid_x = false;
            tracking_world_motion_observed_x = false;
        }
        diagnostics.observer_target_velocity_x_counts_per_second =
            tracking_target_velocity_counts_per_second_x;
    }

    void begin_vertical_takeover(std::chrono::steady_clock::time_point at) noexcept {
        vertical_takeover = {};
        vertical_takeover.elapsed = 0.0f;
        vertical_takeover.pending = true;
        vertical_takeover.at = at;
    }

    float vertical_takeover_limit(const AimFrame& frame, float roi_error,
                                 std::chrono::steady_clock::time_point at) noexcept {
        if (!frame.lock_active) return config.max_counts_per_frame;
        // 关闭软化时沿用共同接管预算，不引入独立暂停或恢复语义。
        if (config.soft_zone_radius_percent <= 0.0f ||
            config.soft_zone_min_strength >= 1.0f) {
            return config.max_counts_per_frame;
        }
        if (frame.recoil_y_owned) {
            // 压枪占用期间不采样接管起点，也不积攒恢复后的Y额度。
            vertical_takeover.gap = true;
            return 0.0f;
        }
        if (vertical_takeover.pending) {
            const float radius = std::min(frame.roi_width, frame.roi_height) *
                0.5f * config.soft_zone_radius_percent / 100.0f;
            const float excess = radius > 0.0f
                ? std::clamp(std::fabs(roi_error) / radius - 1.0f, 0.0f, 1.0f) : 0.0f;
            // 只按首次有效ROI几何延长Y接管，最多增加一个既有周期；
            // 起点冻结，避免误差回落时缩短预算造成突释。不是速度档。
            vertical_takeover.duration = kTargetTransitionSeconds *
                (1.0f + (1.0f - config.soft_zone_min_strength) * excess);
            vertical_takeover.elapsed = 0.0f;
            vertical_takeover.pending = false;
            vertical_takeover.gap = false;
            vertical_takeover.at = at;
        } else if (vertical_takeover.elapsed < vertical_takeover.duration) {
            const auto interval = at - vertical_takeover.at;
            const float dt = vertical_takeover.gap || interval > AimFrame::kObservationHorizon
                ? 0.0f : std::max(0.0f, std::chrono::duration<float>(interval).count());
            vertical_takeover.elapsed = std::min(vertical_takeover.duration,
                vertical_takeover.elapsed + dt);
            vertical_takeover.at = at;
            vertical_takeover.gap = false;
        }
        // 近距离接管也完全沿用既有共同预算。
        if (vertical_takeover.duration <= kTargetTransitionSeconds) {
            return config.max_counts_per_frame;
        }
        return config.max_counts_per_frame *
            std::min(1.0f, vertical_takeover.elapsed / vertical_takeover.duration);
    }

    bool control_tracking(const AimFrame& frame, const Track& track,
                          float feedback_target_x, float feedback_target_y,
                          std::chrono::steady_clock::time_point
                              current_controller_at,
                          AimControlDiagnostics& diagnostics,
                          AimCommand& command) noexcept {
        diagnostics.evaluated = true;
        // 协调属于开启软化后的路径合同；关闭/强度1保留原分轴控制基线。
        const bool coordinated_path = config.soft_zone_radius_percent > 0.0f &&
            config.soft_zone_min_strength < 1.0f;
        const auto limit_tracking_vector = [&](float& x, float& y, float maximum) {
            if (coordinated_path) clamp_tracking_vector(x, y, maximum);
            else clamp_tracking_vector_preserving_y(x, y, maximum);
        };
        const auto limit_tracking_command = [&](int& x, int& y, float maximum) {
            if (coordinated_path) clamp_tracking_command(x, y, maximum);
            else clamp_tracking_command_preserving_y(x, y, maximum);
        };
        const float controller_dt = controller_at ==
                std::chrono::steady_clock::time_point{}
            ? track.prediction_dt
            : clamp_delta_seconds(std::chrono::duration<double>(
                  current_controller_at - controller_at).count());
        diagnostics.controller_dt_ms = controller_dt * 1000.0f;
        controller_at = current_controller_at;
        if (!frame.lock_active) controller_lock_active = false;

        // 短时丢框不发送物理命令。PI 状态只按真实时间连续泄漏，不读取
        // 丢失帧数，也不在重获时重新注入旧滤波方向。
        if (track.predicted) {
            target_transition_gap = true;
            vertical_takeover.gap = true;
            // Observation-owned bias expires with the observer on a prediction-only gap.
            model_residual_x = {};
            const float leak = std::exp(
                -kTrackingIntegralLeakPerSecond * controller_dt);
            feedforward_x *= leak;
            feedforward_y *= leak;
            filtered_x *= leak;
            tracking_filtered_integral_x *= leak;
            tracking_filtered_proportional_x *= leak;
            filtered_y *= leak;
            shaped_x = filtered_x;
            shaped_y = filtered_y;
            residual_x = 0.0f;
            quantization_request_direction_x = 0;
            residual_y = 0.0f;
            previous_command_x = 0.0f;
            previous_command_y = 0.0f;
            tracking_previous_error_x = 0.0f;
            tracking_previous_control_center_x = 0.0f;
            tracking_error_derivative_x = 0.0f;
            tracking_error_derivative_initialized = false;
            tracking_target_velocity_counts_per_second_x = 0.0f;
        tracking_previous_velocity_measurement_valid_x = false;
            tracking_world_motion_observed_x = false;
            diagnostics.feedforward_x_counts = feedforward_x;
            diagnostics.filtered_x_counts = filtered_x;
            diagnostics.shaped_x_counts = shaped_x;
            record_issued_command(
                frame, current_controller_at, 0.0f, 0.0f);
            return false;
        }

        const float error_x =
            (feedback_target_x - frame.control_center_x) *
            frame.source_pixels_per_roi_pixel_x;
        const float error_y = frame.recoil_y_owned ? 0.0f :
            (feedback_target_y - frame.control_center_y) *
            frame.source_pixels_per_roi_pixel_y;
        // 反馈目标可包含预测偏移；closing 导数只观察当前 Track 锚点。
        // 51 点历史 reference 仍可服务速度/prediction，但预测目标不能
        // 回灌实际运动观测，也不能决定是否消费本帧共同平移。
        const float tracking_center_x = current_horizontal_aim_x(track);
        const float track_center_error_x =
            (tracking_center_x - frame.control_center_x) *
            frame.source_pixels_per_roi_pixel_x;
        const bool tracking_motion_initialized =
            tracking_error_derivative_initialized;
        const double track_center_motion_x = tracking_motion_initialized
            ? static_cast<double>(track_center_error_x) - tracking_previous_error_x
            : 0.0f;
        const float current_common_motion_x = common_edge_motion(
                track.horizontal_raw_left_motion_x,
                track.horizontal_raw_right_motion_x) *
            frame.source_pixels_per_roi_pixel_x;
        const float current_common_consistency = std::clamp(
            std::fabs(track.horizontal_control_translation_evidence_x),
            0.0f, 1.0f);
        const auto [delayed_command_x, delayed_command_y] =
            delayed_issued_command(current_controller_at);
        const float tracking_plant_pixels_per_count_x =
            kTrackingPlantSourcePixelsPerCountX;
        // 当前共同边位移同时包含世界目标运动和历史鼠标造成的反向相机
        // 运动。独立背景辨识给出 camera = -gain * delayed_command，因此
        // 二者相减后才是当前目标运动。实测留出证明不能把共同位移本身
        // 再按一致性平方衰减；这里只让推断出的 camera 扣除量随两边几何
        // 一致性连续收敛。第四根保持零证据为零，并避免中等一致性被重复
        // 衰减；它不读取速度或场景。
        // 未按锁键时 Runtime 不会执行本帧预计算命令，清空状态，避免再次
        // 按下时消费一段从未闭环控制过的历史运动。
        const TrackingWorldObservationContext world_observation_context{
            controller_dt, current_common_motion_x, current_common_consistency,
            delayed_command_x, tracking_plant_pixels_per_count_x};
        update_tracking_world_observation_x(
            frame, track, world_observation_context, diagnostics);
        const bool use_current_common_motion_x =
            current_common_motion_x != 0.0f &&
            current_common_consistency > 0.0f;
        const bool derivative_epoch_changed = track.raw_previous_epoch != frame.observation_epoch;
        const bool measured_zero_motion_x = track.raw_observation_pair_valid &&
            !derivative_epoch_changed && track.raw_previous_at < frame.captured_at &&
            track.horizontal_raw_left_motion_x == 0.0f &&
            track.horizontal_raw_right_motion_x == 0.0f;
        if (tracking_motion_initialized && !derivative_epoch_changed) {
            // raw目标静止仍须扣除控制中心移动；不使用框内历史锚点差。
            const double derivative_motion_x = measured_zero_motion_x
                ? (static_cast<double>(tracking_previous_control_center_x) - frame.control_center_x) *
                      frame.source_pixels_per_roi_pixel_x
                : use_current_common_motion_x
                ? static_cast<double>(current_common_motion_x) * current_common_consistency *
                      current_common_consistency
                : track_center_motion_x;
            // 已配对的位移属于源观测区间；到达抖动不能改变这段图像的斜率。
            // 只修正该观测滤波的时基，积分、库存及命令维护仍用控制时刻。
            const float derivative_dt = measured_zero_motion_x
                ? std::chrono::duration<float>(frame.captured_at - track.raw_previous_at).count()
                : diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED
                ? std::chrono::duration<float>(frame.background_motion_x.captured_at -
                      frame.background_motion_x.previous_captured_at).count()
                : controller_dt;
            const double derivative_denominator =
                static_cast<double>(kTrackingErrorDerivativeFilterTimeSeconds) + derivative_dt;
            const double derivative_candidate =
                (static_cast<double>(kTrackingErrorDerivativeFilterTimeSeconds) *
                     tracking_error_derivative_x + derivative_motion_x) / derivative_denominator;
            const bool derivative_valid = std::isfinite(derivative_motion_x) &&
                std::isfinite(derivative_dt) && derivative_dt > 0.0f &&
                std::isfinite(derivative_candidate) &&
                std::fabs(derivative_candidate) <= std::numeric_limits<float>::max();
            // Reject this derivative observation as a whole; the current finite
            // error below becomes the next anchor, so an invalid jump is not replayed.
            tracking_error_derivative_x = derivative_valid
                ? static_cast<float>(derivative_candidate) : 0.0f;
        } else {
            tracking_error_derivative_x = 0.0f;
            tracking_error_derivative_initialized = true;
        }
        tracking_previous_error_x = track_center_error_x;
        tracking_previous_control_center_x = frame.control_center_x;
        const auto pending =
            execution_command_inventory(frame, current_controller_at);
        // Y 保留 fdf6b00 已经实机通过的径向 deadzone 输入。公开/current
        // base X 的语义变化不得借共享模长改写 Y；内部历史 reference 在此
        // 只作为冻结的 Y 尺度输入，不回到 X base、选择或 closing 路径。
        const float vertical_reference_error_x =
            (track.horizontal_reference_x - frame.control_center_x) *
            frame.source_pixels_per_roi_pixel_x;
        const float vertical_error_magnitude =
            std::hypot(vertical_reference_error_x, error_y);
        const float vertical_feedback_magnitude = std::fabs(error_y);
        const float active_error_scale = vertical_feedback_magnitude > 0.0f
            ? std::max(
                0.0f,
                1.0f - config.deadzone_pixels / vertical_feedback_magnitude)
            : 0.0f;
        const float regularized_error_scale =
            active_error_scale * active_error_scale * active_error_scale;
        // X 是本轮唯一实验轴：它的死区比例不再被起跳/腾空的 Y 误差
        // 放大；Y 仍逐位复用既有径向 scale 和后续全部控制状态。
        const float x_error_magnitude = std::fabs(error_x);
        const float active_x_error_scale = x_error_magnitude > 0.0f
            ? std::max(
                0.0f,
                1.0f - config.deadzone_pixels / x_error_magnitude)
            : 0.0f;
        // 共同边与当前误差同向时，目标正在把 X 误差拉大。opening权重
        // 继续服务源相位请求；模型回退还用它让cubic连续靠近quadratic。
        // 当前控制窗若混有反向命令，按方向构成连续减小权重；这不把ACK
        // 当物理效果，也不改变后续库存整形。有效背景的位置反馈在下方独立处理。
        const float x_error_direction = error_x > 0.0f
            ? 1.0f : (error_x < 0.0f ? -1.0f : 0.0f);
        const float pending_alignment_weight = pending.absolute_x > 0.0f
            ? std::clamp(
                  0.5f *
                      (1.0f + x_error_direction * pending.net_x /
                           pending.absolute_x),
                  0.0f,
                  1.0f)
            : 1.0f;
        const float opening_x_weight =
            error_x * current_common_motion_x > 0.0f
            ? current_common_consistency * current_common_consistency *
                  pending_alignment_weight
            : 0.0f;
        // 已消费同帧背景时，世界运动由独立维护量承担，位置反馈只扣一次
        // 既有死区。额外幂次会把持续近中心残差的纠偏压低，而同向积分又被
        // 维护抵扣，导致反馈停留在死区外。缺测及模型回退保留原正则路径。
        const float regularized_x_error_scale =
            diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED
            ? active_x_error_scale
            : active_x_error_scale * active_x_error_scale *
                (active_x_error_scale +
                 opening_x_weight * (1.0f - active_x_error_scale));
        const float proportional_x = error_x * regularized_x_error_scale *
            config.counts_per_pixel_x;
        const float proportional_y = error_y * regularized_error_scale *
            config.counts_per_pixel_y;
        // plant 扣除后的目标速度换算为本帧维持量，而不是把整个延迟窗
        // 位移每帧重复支付。维持量若被当前位置 P 项封顶，就必须永久
        // 保留一份位置误差才能支付目标运动；b4efc021 留出数据中该封顶
        // 覆盖了绝大多数 opening 样本。这里先保存目标维持预算；后续只
        // 补足既有 PI 积分维持量尚未覆盖的部分，P 仍只负责位置修正，
        // 避免把两份维持量直接相加。
        const float target_motion_position_headroom_x = std::max(
            0.0f,
            x_error_magnitude /
                tracking_plant_pixels_per_count_x);
        const float target_motion_maintenance_magnitude_x = std::max(
            0.0f,
            x_error_direction *
                tracking_target_velocity_counts_per_second_x *
                controller_dt);

        // X 的积分包含已学到的维持量。当前点在 deadzone 内换侧并不
        // 证明这份运动已经消失；保留其真实时间泄漏，把本帧能否输出交给
        // 后面的方向投影。死区外换侧仍从零重建，Y 保持原清零合同。
        // Position request and source residual driver are separate roles even when equal here.
        const float dormant_legacy_integral = feedforward_x;
        // Basic own-command accounting is independent of target preview.
        const bool requested_residual_role = true;
        const bool background_role = diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED;
        const bool source_role_changed = model_residual_x.active &&
            model_residual_x.background_active != background_role;
        const float transition_snapshot = shaped_x;
        const auto representable_float = [](double value) {
            return std::isfinite(value) &&
                std::fabs(value) <= static_cast<double>(std::numeric_limits<float>::max());
        };
        double proposed_m = requested_residual_role
            ? static_cast<double>(tracking_target_velocity_counts_per_second_x) * controller_dt : 0.0;
        // 非独立来源的基础维护只使用既有当前误差同向额度；先定资格再映射 R。
        // 不把来源失效或数值失败改写成观测到世界静止。
        if (!background_role && std::isfinite(proposed_m)) {
            proposed_m = static_cast<double>(x_error_direction) * std::max(
                0.0, static_cast<double>(x_error_direction) * proposed_m);
        }
        // 位置比例项评估执行时刻；偏置积分仍只消费真实源误差。
        double proposed_position_request = proportional_x;
        // 诊断候选值只在完整元组通过后提交，不改变控制资格。
        double diagnostic_world_preview = 0.0;
        double diagnostic_unseen = 0.0;
        if (requested_residual_role) {
            const double delay_seconds = static_cast<double>(config.control_delay_ms) / 1000.0;
            const double horizon_seconds = delay_seconds + std::max(0.0,
                std::chrono::duration<double>(current_controller_at - frame.captured_at).count());
            const auto cutoff = frame.captured_at - std::chrono::duration_cast<
                std::chrono::steady_clock::duration>(std::chrono::duration<double>(delay_seconds));
            double unseen_counts = 0.0;
            for (std::size_t offset = 0; offset < issued_command_count; ++offset) {
                const auto& entry = issued_commands[(issued_command_next + issued_commands.size() -
                    1U - offset) % issued_commands.size()];
                const auto effective_at = entry.issued_at;
                if (effective_at <= cutoff) continue;
                if (effective_at <= current_controller_at) unseen_counts += entry.dx_counts;
            }
            if (const auto external = external_motion_issued_sum(frame.external_motion, cutoff, current_controller_at))
                unseen_counts += external->first;
            diagnostic_world_preview = config.enable_delay_compensation && background_role
                ? static_cast<double>(tracking_target_velocity_counts_per_second_x) * horizon_seconds : 0.0;
            diagnostic_unseen = unseen_counts;
            const double execution_error = static_cast<double>(error_x) +
                ((config.enable_delay_compensation && background_role ? static_cast<double>(tracking_target_velocity_counts_per_second_x) * horizon_seconds : 0.0) - unseen_counts) *
                    tracking_plant_pixels_per_count_x;
            const double magnitude = std::fabs(execution_error);
            const double scale = magnitude > 0.0
                ? std::max(0.0, 1.0 - static_cast<double>(config.deadzone_pixels) / magnitude) : 0.0;
            proposed_position_request = execution_error * scale * config.counts_per_pixel_x;
        }
        // 来源切换只重新分配既有浮点总量；源 P 增量不能被执行预览的撤回吞掉。
        // previous_source_p 是实测残差驱动；float_position_counts 仍是已接受执行 P 份额。
        const double mapped_total = static_cast<double>(transition_snapshot) +
            static_cast<double>(proportional_x) - model_residual_x.previous_source_p;
        double proposed_residual_counts = model_residual_x.active && !source_role_changed
            ? static_cast<double>(model_residual_x.counts) +
                static_cast<double>(proportional_x) * kTrackingIntegralGainPerSecond * controller_dt
            : (model_residual_x.active
                ? mapped_total - proposed_position_request - proposed_m
                : static_cast<double>(transition_snapshot) -
                    model_residual_x.float_position_counts - proposed_m);
        // 缺少独立世界来源时，反馈积分沿用基础位置 I 的换侧职责。
        if (requested_residual_role && !background_role &&
            static_cast<double>(error_x) * proposed_residual_counts <= 0.0 &&
            x_error_magnitude > config.deadzone_pixels) {
            proposed_residual_counts = 0.0;
        }
        if (std::isfinite(proposed_residual_counts)) {
            proposed_residual_counts = std::clamp(proposed_residual_counts,
                -static_cast<double>(config.max_counts_per_frame),
                static_cast<double>(config.max_counts_per_frame));
        }
        const double proposed_pi = proposed_position_request + proposed_residual_counts;
        // Validate the complete new-role tuple before mutating its state. The AW bound
        // uses existing output cap, not a new coordinate or velocity ceiling.
        const double proposed_aw_bound = std::fabs(proposed_residual_counts) +
            (static_cast<double>(config.max_counts_per_frame) + std::fabs(proposed_m) +
                std::fabs(proposed_pi));
        const bool residual_tuple_valid = representable_float(proposed_position_request) &&
            representable_float(proposed_m) &&
            representable_float(proposed_residual_counts) && representable_float(proposed_pi) &&
            representable_float(proposed_pi + proposed_m) &&
            representable_float(static_cast<double>(proportional_x) / controller_dt) &&
            representable_float(proposed_aw_bound);
        const bool residual_role = requested_residual_role && residual_tuple_valid;
        const float nominal_request = residual_role ? static_cast<float>(proposed_m) : 0.0f;
        const float residual_position_request = residual_role
            ? static_cast<float>(proposed_position_request) : proportional_x;
        // 这里记录滤波、限幅和抗饱和之前实际提交的请求份额。
        diagnostics.execution_proportional_x_counts = residual_position_request;
        diagnostics.residual_role_x = residual_role;
        diagnostics.residual_background_role_x = residual_role && background_role;
        diagnostics.execution_world_preview_x_counts = residual_role ? diagnostic_world_preview : 0.0;
        diagnostics.execution_unseen_command_x_counts = residual_role ? diagnostic_unseen : 0.0;
        const bool role_changed = residual_role != model_residual_x.active;
        if (role_changed || (residual_role && source_role_changed)) {
            if (residual_role) {
                // Reclassify only the previous accepted floating position share.
                // A new observed P increment must survive source-role entry.
                filtered_x = static_cast<float>(proposed_pi);
                tracking_filtered_proportional_x = residual_position_request;
                tracking_filtered_integral_x = static_cast<float>(proposed_pi) - residual_position_request;
            } else {
                feedforward_x = std::clamp(transition_snapshot - proportional_x,
                    -config.max_counts_per_frame, config.max_counts_per_frame);
                filtered_x = transition_snapshot;
            }
            model_residual_x.active = residual_role;
        }
        if (residual_role) {
            model_residual_x.counts = static_cast<float>(proposed_residual_counts);
            model_residual_x.background_active = background_role;
        }
        if (!residual_role &&
            error_x * feedforward_x <= 0.0f &&
            x_error_magnitude > config.deadzone_pixels) {
            feedforward_x = 0.0f;
        }
        if (feedforward_y != 0.0f &&
            error_y * feedforward_y <= 0.0f) {
            feedforward_y = 0.0f;
        }
        const float integral_leak = std::exp(
            -kTrackingIntegralLeakPerSecond * controller_dt);
        // 保持既有积分泄漏；初始化尚无已执行控制区间，
        // 无延迟路径首帧不把虚拟 dt 预支为额外积分。
        const float x_integral_leak = integral_leak;
        const float x_integral_dt = controller_dt;
        const float integral_driver_x = proportional_x;
        if (!residual_role) {
        feedforward_x = feedforward_x * x_integral_leak +
            integral_driver_x * kTrackingIntegralGainPerSecond * x_integral_dt;
        }
        feedforward_y = feedforward_y * integral_leak +
            proportional_y * kTrackingIntegralGainPerSecond * controller_dt;
        feedforward_x = std::clamp(
            feedforward_x,
            -config.max_counts_per_frame,
            config.max_counts_per_frame);
        feedforward_y = std::clamp(
            feedforward_y,
            -kTrackingVerticalIntegralMaximumCounts,
            kTrackingVerticalIntegralMaximumCounts);

        // prediction 关闭时公有控制点必须继续等于当前 Track 锚点，不能用
        // 历史 endpoint 改写目标几何。但当前帧从 source time 到 control
        // time 已经发生一段真实时域：只在滤波误差继续同向 opening 时，
        // 把该时域内尚会增长的误差换算为同向请求。配置输出延迟仍只由
        // pending/inventory 表达，避免重复预测同一在途命令。位移不超过
        // 当前误差，且 deadzone scale 连续归零，避免在基础点附近凭导数
        // 自行造命令。
        const float observation_age_seconds = static_cast<float>(std::clamp(
            std::chrono::duration<double>(
                current_controller_at - frame.captured_at).count(),
            0.0,
            static_cast<double>(kMaxObservationAgeSeconds)));
        const float source_phase_horizon_seconds = config.enable_delay_compensation ? observation_age_seconds : 0.0f;
        const float opening_error_slope_x = std::max(
            0.0f, x_error_direction * tracking_error_derivative_x);
        const float source_phase_displacement_x = std::min(
            x_error_magnitude,
            opening_error_slope_x * source_phase_horizon_seconds);
        const float source_phase_request_magnitude_x = std::min(
            std::fabs(proportional_x),
            source_phase_displacement_x * active_x_error_scale *
                active_x_error_scale *
                opening_x_weight * config.counts_per_pixel_x);
        const float source_phase_request_x =
            x_error_direction * source_phase_request_magnitude_x;
        diagnostics.observer_phase_command_x_counts =
            residual_role ? 0.0f : source_phase_request_x;

        // 保存本帧实际进入线性请求的 I；后续 back-calculation 回写积分
        // 状态但不追溯改变当前滤波输入；回写值仍按原路径用于本帧运动去重。
        float tracking_integral_input_x = feedforward_x;
        float tracking_proportional_input_x = residual_role ? residual_position_request : proportional_x;
        const float residual_pi_request = residual_position_request + model_residual_x.counts;
        const float unconstrained_x = residual_role ? residual_pi_request :
            proportional_x + feedforward_x + source_phase_request_x;
        const float unconstrained_y = proportional_y + feedforward_y;
        float desired_x = unconstrained_x;
        float desired_y = unconstrained_y;
        limit_tracking_vector(
            desired_x, desired_y, config.max_counts_per_frame);
        if (unconstrained_x != 0.0f) {
            tracking_integral_input_x *= desired_x / unconstrained_x;
            tracking_proportional_input_x *= desired_x / unconstrained_x;
        }
        const float tracking_before_history_x = desired_x;
        // 外部已执行位移不属于Aim请求：只在总执行库存/相机模型扣账，不把
        // 它作为Aim的已接受输出回写积分；共享arbiter拒绝仍确认Aim零命令。
        // Åström/Rundqwist 的 tracking anti-windup：执行器实际可接受向量与
        // 线性 PI 请求之差连续回写状态。这里唯一硬上限就是既有物理向量
        // 上限，不再另建 pending、probe、相位或速度门。
        const float anti_windup_alpha = 1.0f - std::exp(
            -kTrackingAntiWindupGainPerSecond * controller_dt);
        if (!residual_role) feedforward_x += (desired_x - unconstrained_x) * anti_windup_alpha;
        feedforward_y += (desired_y - unconstrained_y) * anti_windup_alpha;
        feedforward_x = std::clamp(
            feedforward_x,
            -config.max_counts_per_frame,
            config.max_counts_per_frame);
        feedforward_y = std::clamp(
            feedforward_y,
            -kTrackingVerticalIntegralMaximumCounts,
            kTrackingVerticalIntegralMaximumCounts);

        // backend completion 只证明整数命令已完成后端接口，不代表已经观察到
        // 物理效果。这里不把 counts 投影成图像位移，只用完成时间在既有
        // 15 ms 控制窗中的剩余比例形成连续有符号库存；旧向库存越多，当前
        // 新向请求越平滑地收缩。它没有候选、驻留或锁存状态，也不会反向
        // 生成旧方向命令，因此不是 pending/reverse 门或 plant observer。
        if (desired_x != 0.0f) {
            const float request_direction = desired_x > 0.0f ? 1.0f : -1.0f;
            const float opposed_completed_x = std::max(
                0.0f,
                -request_direction * pending.backend_completed_weighted_x);
            if (opposed_completed_x > 0.0f) {
                const float requested_magnitude = std::fabs(desired_x);
                float history_adjusted_x = desired_x *
                    requested_magnitude /
                    (requested_magnitude + opposed_completed_x);
                if (diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED) {
                    // 当前同源观测的 P 只承担位置纠偏；完成库存并非已验证的
                    // 未来位移，不能仅因旧维护请求增多就继续压低这份反馈。
                    // 保留原扣减量，但最多扣除本次限幅后实际同向非 P 份额。
                    const float proportional_after_cap_x = unconstrained_x != 0.0f
                        ? proportional_x * tracking_before_history_x / unconstrained_x
                        : 0.0f;
                    const float extra_request_x = desired_x - proportional_after_cap_x;
                    const float available_extra = std::max(
                        0.0f, request_direction * extra_request_x);
                    const float history_reduction = requested_magnitude - std::fabs(history_adjusted_x);
                    const float applied_history_reduction = std::min(
                        history_reduction, available_extra);
                    history_adjusted_x = desired_x - request_direction * applied_history_reduction;
                    if (available_extra > 0.0f) {
                        // P 被单独保留后，总请求比例不再代表实际 I 的缩放。
                        // 非 P 按同一真实扣减比例缩放，后续维护信用只扣已输出 I。
                        tracking_integral_input_x *=
                            1.0f - applied_history_reduction / available_extra;
                    }
                }
                // 复用现有 30/s tracking time constant，把历史整形造成的
                // 请求差连续回写 X 积分；上方饱和 back-calculation 保持原样。
                feedforward_x +=
                    (history_adjusted_x - desired_x) * anti_windup_alpha;
                feedforward_x = std::clamp(
                    feedforward_x,
                    -config.max_counts_per_frame,
                    config.max_counts_per_frame);
                desired_x = history_adjusted_x;
            }
        }
        if (tracking_before_history_x != 0.0f &&
            diagnostics.background_motion_use_x != AimBackgroundMotionUse::CONSUMED) {
            tracking_integral_input_x *= desired_x / tracking_before_history_x;
            tracking_proportional_input_x *= desired_x / tracking_before_history_x;
        }
        diagnostics.proportional_x_counts = proportional_x;
        // 本帧实际进入线性请求的残差，不是抗饱和后的状态或休眠旧积分。
        diagnostics.feedforward_x_counts = residual_role ? model_residual_x.counts : feedforward_x;
        diagnostics.desired_before_reverse_x_counts = unconstrained_x;
        diagnostics.delayed_command_x_counts = delayed_command_x;
        diagnostics.pending_net_x_counts = pending.net_x;
        diagnostics.pending_absolute_x_counts = pending.absolute_x;
        diagnostics.pending_positive_x = pending.has_positive_x;
        diagnostics.pending_negative_x = pending.has_negative_x;

        // 记录库存整形后的实际滤波输入；desired_before_reverse 是更早的
        // 线性请求，而 desired_x_counts 在末段会被最终整形值覆盖。
        diagnostics.history_adjusted_x_counts = desired_x;
        diagnostics.error_derivative_x_source_pixels_per_second =
            tracking_error_derivative_x;
        diagnostics.opening_weight_x = opening_x_weight;

        if (residual_role) {
            desired_x = residual_pi_request;
            // Active PI is capped after its shared filter, so do not pre-cap its P ledger twice.
            tracking_proportional_input_x = residual_position_request;
            tracking_integral_input_x = model_residual_x.counts;
        }
        // 空窗不蓄接管额度；同身份短丢失不启动新的过渡，但未完成的
        // 过渡从当前有效步继续。新身份的controller已清空旧PI和余数。
        const float vertical_allowance = vertical_takeover_limit(frame,
            feedback_target_y - frame.control_center_y, current_controller_at);
        const bool target_transition_active = frame.lock_active &&
            target_transition_seconds < kTargetTransitionSeconds;
        float target_transition_weight = 1.0f;
        if (target_transition_active) {
            const auto interval = current_controller_at - target_transition_at;
            const float active_dt = target_transition_gap ||
                    interval > AimFrame::kObservationHorizon
                ? 0.0f : std::max(0.0f, std::chrono::duration<float>(interval).count());
            target_transition_gap = false;
            target_transition_at = current_controller_at;
            target_transition_seconds = std::min(kTargetTransitionSeconds,
                target_transition_seconds + active_dt);
            target_transition_weight = target_transition_seconds / kTargetTransitionSeconds;
            const float original_x = desired_x;
            const float original_y = desired_y;
            limit_tracking_vector(desired_x, desired_y,
                config.max_counts_per_frame);
            desired_x *= target_transition_weight;
            desired_y *= target_transition_weight;
            if (original_x != 0.0f) {
                tracking_integral_input_x *= desired_x / original_x;
                tracking_proportional_input_x *= desired_x / original_x;
            }
            // 实际允许量回写，避免过渡结束释放未执行的积分请求。
            if (!residual_role)
                feedforward_x += (desired_x - original_x) * anti_windup_alpha;
            feedforward_y = std::clamp(
                feedforward_y + (desired_y - original_y) * anti_windup_alpha,
                -kTrackingVerticalIntegralMaximumCounts,
                kTrackingVerticalIntegralMaximumCounts);
        }
        // 分轴一阶滤波保留用户 smoothing。旧二维方向重排会把既有 Y 模长
        // 瞬时搬到 X；这里每轴独立按自身零点连续通过，不再共享模长。
        // 松键预计算仍服务观测和预测，但它不是已执行输出。真正接管时
        // 从零输出按既有平滑比例起步，不直通新目标或预计算的满幅请求；
        // 不清空源观测、预测、控制时间及已完成命令库存。
        const bool taking_control = frame.lock_active && !controller_lock_active &&
            controller_has_history;
        // 接管时输出斜坡也从零起步，避免把松键期间预计算的命令直接当已执行量。
        if (taking_control && config.output_slew_counts_per_second > 0.0f) {
            previous_command_x = 0.0f;
            previous_command_y = 0.0f;
        }
        const bool initialize_filter = !controller_initialized || taking_control;
        // 无前序控制样本的冷启动保留原契约；这里处理已有预计算/旧目标
        // 到当前目标的接管，不改变从中途开始的离线冷启动闭环。
        const float initial_filter_weight = taking_control && !target_transition_active
            ? config.smoothing : 1.0f;
        if (taking_control) {
            // 残差PI的持续路径在滤波后限幅；接管起点须先落在同一个
            // 输出安全域内，否则大误差乘平滑比例后仍会直接顶满。
            const float requested_x = desired_x;
            limit_tracking_vector(
                desired_x, desired_y, config.max_counts_per_frame);
            if (requested_x != 0.0f) {
                tracking_integral_input_x *= desired_x / requested_x;
                tracking_proportional_input_x *= desired_x / requested_x;
            }
            filtered_x = filtered_y = 0.0f;
            tracking_filtered_integral_x = tracking_filtered_proportional_x = 0.0f;
            residual_x = residual_y = 0.0f;
            quantization_request_direction_x = 0;
        }
        enum class FilterUpdate { Reset, Initialize, Smooth };
        const auto filter_axis = [&](float desired, float error,
                                     float& filtered) {
            // 原始图像误差已经过零时，即使还落在软死区、比例项为零，也
            // 必须清掉上一侧的滤波输出；否则它会继续把准星推过目标，直至
            // 反侧走出死区才释放，形成可见的小幅往返。
            if (filtered != 0.0f && filtered * error <= 0.0f) {
                filtered = 0.0f;
                return FilterUpdate::Reset;
            }
            if (initialize_filter) {
                filtered = desired * initial_filter_weight;
                return FilterUpdate::Initialize;
            }
            const float candidate =
                filtered + (desired - filtered) * config.smoothing;
            if (candidate * desired < 0.0f) {
                filtered = 0.0f;
                return FilterUpdate::Reset;
            }
            filtered = candidate;
            return FilterUpdate::Smooth;
        };
        // 与积分保持同一状态寿命：死区内仅抑制不朝当前点的实际请求，
        // 不清除滤波记忆后又从零爬升。否则一次亚像素换侧即使没有改变
        // 目标运动，也会同时丢掉积分与已经平滑好的维持量。
        FilterUpdate x_filter_update;
        if (residual_role || x_error_magnitude <= config.deadzone_pixels) {
            filtered_x = !initialize_filter
                ? filtered_x + (desired_x - filtered_x) * config.smoothing
                : desired_x * initial_filter_weight;
            x_filter_update = !initialize_filter
                ? FilterUpdate::Smooth : FilterUpdate::Initialize;
        } else {
            x_filter_update = filter_axis(desired_x, error_x, filtered_x);
        }
        // 份额复用实际滤波转移结果，避免另写一套过零/reset 判据。
        switch (x_filter_update) {
        case FilterUpdate::Reset:
            tracking_filtered_integral_x = 0.0f;
            tracking_filtered_proportional_x = 0.0f;
            break;
        case FilterUpdate::Initialize:
            tracking_filtered_integral_x = tracking_integral_input_x * initial_filter_weight;
            tracking_filtered_proportional_x = tracking_proportional_input_x * initial_filter_weight;
            break;
        case FilterUpdate::Smooth:
            tracking_filtered_integral_x +=
                (tracking_integral_input_x - tracking_filtered_integral_x) *
                    config.smoothing;
            tracking_filtered_proportional_x +=
                (tracking_proportional_input_x - tracking_filtered_proportional_x) *
                    config.smoothing;
            break;
        }
        const auto y_filter_update = filter_axis(desired_y, error_y, filtered_y);
        controller_initialized = true;
        controller_lock_active = frame.lock_active;
        controller_has_history = true;
        const float tracking_before_filter_cap_x = filtered_x;
        // 观测更新可重投影已有PI记忆；滤波后也守住本阶段额度，不能由
        // 空窗恢复前的状态绕过缓入。后续份额同步及anti-windup消费此实际值。
        const float filter_y_limit = config.max_counts_per_frame * target_transition_weight;
        const float filter_y_before = std::clamp(filtered_y, -filter_y_limit, filter_y_limit);
        limit_tracking_vector(filtered_x, filtered_y, filter_y_limit);
        feedforward_y = std::clamp(feedforward_y +
            (filtered_y - filter_y_before) * anti_windup_alpha,
            -kTrackingVerticalIntegralMaximumCounts, kTrackingVerticalIntegralMaximumCounts);
        if (tracking_before_filter_cap_x != 0.0f) {
            tracking_filtered_integral_x *=
                filtered_x / tracking_before_filter_cap_x;
            tracking_filtered_proportional_x *=
                filtered_x / tracking_before_filter_cap_x;
        }
        diagnostics.filter_reset_x = x_filter_update == FilterUpdate::Reset;
        diagnostics.pre_eligibility_filtered_x_counts = filtered_x;
        diagnostics.filtered_integral_x_counts = tracking_filtered_integral_x;
        // 同帧背景支持的同向运动在非清理帧仍需维护，旧向命令库存不能
        // 整项撤销这份请求。清理帧与缺测沿用原库存策略；后续位置额度、
        // 积分去重和二维上限保持不变，不把预算直接当作最终输出。
        const float eligible_target_motion_magnitude_x =
            diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED &&
                x_filter_update != FilterUpdate::Reset
            ? target_motion_maintenance_magnitude_x
            : target_motion_maintenance_magnitude_x * pending_alignment_weight;
        diagnostics.target_motion_maintenance_x_counts =
            x_error_direction * eligible_target_motion_magnitude_x;
        // PI 校正图像特征位置残差，目标运动观察器提供目标运动维持量。
        // 未见 opening 时，同向积分可能已学习到同一扰动，继续只补二者
        // 缺口，避免重复支付；当前左右边共同位移仍让误差增大时，则按既有
        // opening 连续证据保留相同比例的积分残差，不再每帧把观察器维持量
        // 全部抵消。下方分别约束位置尾部与新增运动请求，不保证整数输出或物理
        // 位移恰好封顶于误差；组合输出仍经过原二维 counts 上限。
        // 积分中受到运动证据支持的份额可承担持续维持，不能因近中心扰动整体裁掉。
        // 仅限制超出当前几何额度及受支持份额的位置/phase 尾部；对原净请求
        // 取 min 保留异号份额的抵消，不会凭分解增加输出。H 仍是软件额度，
        // 不把它声明为已验证的物理位移上限，也不改后续运动追加去重。
        const float same_direction_integral_x = std::max(
            0.0f, x_error_direction * tracking_filtered_integral_x);
        // 积分也可能积累位置纠偏，不能一概称为目标运动维护而绕过几何额度。
        // 同帧背景可用时，仅让当前运动估计支持的部分保留该豁免；缺测沿用原合同。
        // 库存已在实际滤波输入中处理，这里不重复乘 pending alignment。
        const float preserved_integral_magnitude_x =
            diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED
            ? std::min(same_direction_integral_x, std::max(0.0f,
                  x_error_direction * tracking_target_velocity_counts_per_second_x *
                      controller_dt))
            : same_direction_integral_x;
        // 已配对的当前观测直接支付当前位置纠偏；积分和相位继续原滤波，
        // 内部总滤波状态保留，避免改变 Reset 和余数保护。
        const float current_position_filtered_x =
            diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED &&
                x_filter_update != FilterUpdate::Reset
            ? filtered_x - tracking_filtered_proportional_x + tracking_proportional_input_x
            : filtered_x;
        const float eligible_filtered_x = x_error_direction * std::min(
            std::max(0.0f, x_error_direction * current_position_filtered_x),
            std::max(target_motion_position_headroom_x,
                     preserved_integral_magnitude_x));
        // 误差仍在同向扩大时，仅用当前位置额度支付维护量会保留跟随误差。
        // 复用既有opening权重，让本帧总额度从H靠近max(H,M)；只释放
        // 已有同源运动预算，不额外造维护请求。收拢、缺测和Reset沿用H，
        // PI自身额度与下方积分去重、二维上限保持不变。
        const float opening_motion_headroom_x =
            diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED &&
                x_filter_update != FilterUpdate::Reset
            ? opening_x_weight * std::max(0.0f,
                  eligible_target_motion_magnitude_x - target_motion_position_headroom_x)
            : 0.0f;
        const float remaining_motion_headroom_x = std::max(
            0.0f, target_motion_position_headroom_x + opening_motion_headroom_x -
                std::max(0.0f, x_error_direction * eligible_filtered_x));
        const float integral_x_toward_target = std::max(
            0.0f, x_error_direction * feedforward_x);
        const float target_motion_request_magnitude_x = std::min(
            remaining_motion_headroom_x,
            std::max(
                0.0f,
                eligible_target_motion_magnitude_x -
                    integral_x_toward_target * (1.0f - opening_x_weight)));
        const float target_motion_request_x =
            x_error_direction * target_motion_request_magnitude_x;
        // 位置纠偏仍投影到当前误差；运动维护另按当前同源证据授权。
        // 两者净合成后只经过一次二维限幅和量化，不分别执行两个整数。
        float applied_maintenance_request_x = target_motion_request_x;
        float motion_compensated_x =
            eligible_filtered_x + applied_maintenance_request_x;
        float current_supported_maintenance_x = 0.0f;
        // 同源双边与observer支持的运动职责不随位置误差换侧而改变。
        // 非Reset时，双边共同方向与observer确认资格，当前中心位移决定幅度。
        // 同向双边取小还会每帧扣掉半宽变化的绝对值，宽度往返也持续少付；
        // 中心差分分离这份形变，减速仍由当前位移立即收回额度。
        // 缺测、无共同方向和精确零误差仍沿用上方原路径。
        // PI中实际输出的同向积分可承担维护，扣除该交集后只补剩余额度；
        // 未输出的积分不能抵扣，反向PI也不能抵扣，避免重复支付或少付。
        if (diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED &&
                x_filter_update != FilterUpdate::Reset) {
            const float world_common = common_edge_motion(
                track.horizontal_raw_left_motion_x - frame.background_motion_x.dx_roi_pixels,
                track.horizontal_raw_right_motion_x - frame.background_motion_x.dx_roi_pixels);
            if (world_common * tracking_target_velocity_counts_per_second_x > 0.0f) {
                const float observation_dt = std::chrono::duration<float>(
                    frame.background_motion_x.captured_at -
                    frame.background_motion_x.previous_captured_at).count();
                const float current_supported_motion = std::fabs(0.5f * (
                    track.horizontal_raw_left_motion_x +
                    track.horizontal_raw_right_motion_x) -
                    frame.background_motion_x.dx_roi_pixels) *
                    frame.source_pixels_per_roi_pixel_x / tracking_plant_pixels_per_count_x *
                    controller_dt / observation_dt;
                const float supported_maintenance = std::copysign(
                    current_supported_motion, world_common);
                if (std::isfinite(current_supported_motion)) {
                    current_supported_maintenance_x = supported_maintenance;
                    if (world_common * error_x != 0.0f) {
                        const float maintenance_direction = std::copysign(1.0f, supported_maintenance);
                        const float integral_credit = std::min(
                            std::max(0.0f, maintenance_direction * tracking_filtered_integral_x),
                            std::max(0.0f, maintenance_direction * eligible_filtered_x));
                        applied_maintenance_request_x = maintenance_direction * std::max(
                            0.0f, std::fabs(supported_maintenance) - integral_credit);
                        motion_compensated_x = eligible_filtered_x + applied_maintenance_request_x;
                        diagnostics.target_motion_maintenance_x_counts = supported_maintenance;
                    }
                }
            }
        }
        // P沿执行误差纠偏；R仍含源位置积分，不能随执行P归零整份丢弃。
        // 独立背景下只在已有|M|内补回同运动方向或同源误差方向的份额，
        // 防止旧反向积分抵消当前两种证据。微小M不能授权大幅静态积分。
        // 缺测和关闭补偿保持原反馈职责；不从ACK或背景差在线学习plant。
        const float residual_position_direction = background_role
            ? (residual_position_request > 0.0f ? 1.0f : (residual_position_request < 0.0f ? -1.0f : 0.0f))
            : x_error_direction;
        const float projected_pi = residual_position_direction *
            std::max(0.0f, residual_position_direction * filtered_x);
        float residual_eligible_pi = background_role && !config.enable_delay_compensation
            ? filtered_x
            : projected_pi;
        float residual_eligible_p = tracking_filtered_proportional_x *
            (filtered_x != 0.0f ? residual_eligible_pi / filtered_x : 1.0f);
        if (residual_role && background_role && config.enable_delay_compensation) {
            const float projected_p = residual_position_direction *
                std::max(0.0f, residual_position_direction * tracking_filtered_proportional_x);
            const float separated_pi = projected_p + tracking_filtered_integral_x;
            const float extra_pi = separated_pi - projected_pi;
            const bool supported_direction =
                extra_pi * nominal_request > 0.0f || extra_pi * error_x > 0.0f;
            const float support = supported_direction
                ? std::min(1.0f, std::fabs(nominal_request) / std::fabs(extra_pi))
                : 0.0f;
            residual_eligible_pi += support * extra_pi;
            // PI与P按同一接受比例分配，R的抗饱和只跟踪自身剩余份额。
            residual_eligible_p += support * (projected_p - residual_eligible_p);
        }
        if (residual_role) {
            applied_maintenance_request_x = nominal_request;
            motion_compensated_x = residual_eligible_pi + nominal_request;
        }
        const float allocation_total_before_cap = motion_compensated_x;
        const float allocation_m_before_cap = residual_role ? nominal_request : 0.0f;
        const float floating_position_before_cap = residual_role
            ? residual_eligible_p
            : (current_position_filtered_x != 0.0f
                ? (diagnostics.background_motion_use_x == AimBackgroundMotionUse::CONSUMED &&
                        x_filter_update != FilterUpdate::Reset
                    ? tracking_proportional_input_x : tracking_filtered_proportional_x) *
                    (eligible_filtered_x / current_position_filtered_x)
                : 0.0f);
        float motion_compensated_y = filtered_y;
        // Y 的总位置请求只支付尚未被源图像见证的库存以外份额。
        if (motion_compensated_y * error_y > 0.0f) {
            float unseen_y = 0.0f;
            const auto cutoff = frame.captured_at - std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<float>(config.control_delay_ms / 1000.0f));
            for (std::size_t offset=0; offset<issued_command_count; ++offset) {
                const auto& entry=issued_commands[(issued_command_next+issued_commands.size()-1U-offset)%issued_commands.size()];
                const auto stamp=entry.issued_at;
                if(stamp<=cutoff) continue;
                if(stamp<=current_controller_at) unseen_y+=entry.dy_counts;
            }
            if (const auto external = external_motion_issued_sum(frame.external_motion, cutoff, current_controller_at))
                unseen_y += static_cast<float>(external->second);
            const float direction_y = error_y > 0.0f ? 1.0f : -1.0f;
            const float remaining_y_counts=std::max(0.0f,
                std::fabs(error_y)*config.counts_per_pixel_y/kControllerPendingCommandResponse -
                std::max(0.0f,direction_y*unseen_y));
            const float constrained_y=direction_y*std::min(std::fabs(motion_compensated_y),remaining_y_counts);
            feedforward_y=std::clamp(feedforward_y+(constrained_y-motion_compensated_y)*anti_windup_alpha,
                -kTrackingVerticalIntegralMaximumCounts,kTrackingVerticalIntegralMaximumCounts);
            motion_compensated_y=constrained_y;
        }
        const float allocation_y_before = std::clamp(motion_compensated_y,
            -config.max_counts_per_frame, config.max_counts_per_frame);
        limit_tracking_vector(motion_compensated_x, motion_compensated_y, config.max_counts_per_frame);
        feedforward_y = std::clamp(feedforward_y +
            (motion_compensated_y - allocation_y_before) * anti_windup_alpha,
            -kTrackingVerticalIntegralMaximumCounts, kTrackingVerticalIntegralMaximumCounts);
        // 残差角色的输出使用实际 PI+M 分配；旧 eligible_filtered 只是
        // 未消费的兼容路径结果，不能拿它从总量反推实际维护量。
        const float accepted_maintenance_after_cap_x = residual_role
            ? allocation_m_before_cap * (allocation_total_before_cap != 0.0f
                  ? motion_compensated_x / allocation_total_before_cap : 1.0f)
            : motion_compensated_x - eligible_filtered_x;
        const float reported_filtered_x = residual_role
            ? motion_compensated_x - accepted_maintenance_after_cap_x
            : eligible_filtered_x;
        diagnostics.modelled_response_x_counts = accepted_maintenance_after_cap_x;
        // 导数状态不回写 PI、anti-windup 或既有 smoothing。只消费朝零
        // closing slope，并从当前误差同向的 X 请求中连续扣减；扣减预算
        // 不超过该同向余量，因此滤波残留不能自行产生反向命令。
        const float error_direction_x = error_x > 0.0f
            ? 1.0f : (error_x < 0.0f ? -1.0f : 0.0f);
        const float same_direction_request_x = std::max(
            0.0f, error_direction_x * motion_compensated_x);
        const bool derivative_closing_evidence_x =
            !use_current_common_motion_x ||
            error_x * current_common_motion_x < 0.0f;
        const float closing_slope_x = derivative_closing_evidence_x
            ? std::max(
                  0.0f, -error_direction_x * tracking_error_derivative_x)
            : 0.0f;
        const float derivative_damping_x = std::min(
            same_direction_request_x,
            kTrackingErrorDerivativeGainSeconds * closing_slope_x *
                config.counts_per_pixel_x);
        // backend completion/ACK 不是已经从 Observation 见证的物理位移，
        // 不能作为同向追赶的额外制动量。X 只保留由当前图像误差闭合斜率
        // 形成的连续导数阻尼；诊断字段保留为 false 以兼容既有报告契约。
        diagnostics.closing_response_tapered_x = false;
        shaped_x = motion_compensated_x -
            error_direction_x * derivative_damping_x;
        shaped_y = motion_compensated_y;
        const float before_transition_x = shaped_x;
        const float before_transition_y = shaped_y;
        // PI之后补入的运动维持也必须遵守接管预算，不能首帧绕过零起点。
        if (target_transition_active) {
            limit_tracking_vector(shaped_x, shaped_y,
                config.max_counts_per_frame * target_transition_weight);
        }
        const float transition_accept_x = before_transition_x != 0.0f
            ? shaped_x / before_transition_x : 1.0f;
        // 静态纠偏仍按ROI几何分轴弱化；当前背景支撑的运动维护在下方
        // 单独分配，不让另一轴误差抬高本轴强度，也不改已发库存。
        const float zone_radius = std::min(frame.roi_width, frame.roi_height) *
            0.5f * config.soft_zone_radius_percent / 100.0f;
        const auto zone_strength = [&](float roi_error) {
            if (zone_radius <= 0.0f || config.soft_zone_min_strength == 1.0f) return 1.0f;
            const float t = std::clamp(std::fabs(roi_error) / zone_radius, 0.0f, 1.0f);
            return config.soft_zone_min_strength +
                (1.0f - config.soft_zone_min_strength) * t * t * (3.0f - 2.0f * t);
        };
        float soft_x = zone_strength(feedback_target_x - frame.control_center_x);
        if (soft_x < 1.0f) {
            // ROI软区可能比目标宽，不能仅因靠近画面中心就提前削弱追赶。
            // 只认当前匹配观测的横向安全内窗；预测点和历史框不提供捕获资格。
            float capture_weight_x = 0.0f;
            if (track.matched_observation_valid) {
                const float center_x = 0.5f * (track.matched_observation_x1 +
                    track.matched_observation_x2);
                const float half_width = (track.matched_observation_x2 -
                    track.matched_observation_x1) * config.body_aim_range_percent / 200.0f;
                float safe_min_x = center_x - half_width;
                float safe_max_x = center_x + half_width;
                if (track.current_body_anchor && !track.matched_observation_head_only) {
                    safe_min_x = std::max(safe_min_x, track.current_body_anchor->visible_min_x);
                    safe_max_x = std::min(safe_max_x, track.current_body_anchor->visible_max_x);
                }
                if (std::isfinite(safe_min_x) && std::isfinite(safe_max_x) &&
                    safe_max_x > safe_min_x) {
                    const float safe_center = 0.5f * (safe_min_x + safe_max_x);
                    const float safe_half_width = 0.5f * (safe_max_x - safe_min_x);
                    const float depth = std::clamp(1.0f -
                        std::fabs(frame.control_center_x - safe_center) / safe_half_width,
                        0.0f, 1.0f);
                    capture_weight_x = depth * depth * (3.0f - 2.0f * depth);
                }
            }
            // 窗外和边界保持追赶，入窗才连续恢复原弱化；离开立即撤销，
            // 不锁存“曾经追上”，也不把横向几何当Y命中或开火许可。
            soft_x = 1.0f - capture_weight_x * (1.0f - soft_x);
        }
        float soft_y = zone_strength(feedback_target_y - frame.control_center_y);
        shaped_x *= soft_x;
        shaped_y *= soft_y;
        float accepted_soft_maintenance = accepted_maintenance_after_cap_x *
            transition_accept_x * soft_x;
        float soft_allocation_accept_x = 1.0f;
        if (soft_x < 1.0f && residual_role && background_role &&
                nominal_request != 0.0f && current_supported_maintenance_x != 0.0f) {
            // 只归还本源区间双边世界位移所支撑的维护份额。背景可用本身
            // 不证明目标仍在运动；停止、形变或缺测不能保住滤波历史尾量。
            const float supported_fraction = static_cast<float>(std::clamp(
                static_cast<double>(current_supported_maintenance_x) / nominal_request,
                0.0, 1.0));
            const float restored_maintenance = accepted_maintenance_after_cap_x *
                transition_accept_x * supported_fraction * (1.0f - soft_x);
            shaped_x += restored_maintenance;
            accepted_soft_maintenance += restored_maintenance;
            // PI与M可能反向抵消，改变分配后净请求可增大，必须再次守住
            // 同一二维和接管额度；同步接受比例不能把新增M记成PI。
            const float requested_soft_x = shaped_x;
            const float allocation_limit = config.max_counts_per_frame * target_transition_weight;
            limit_tracking_vector(shaped_x, shaped_y, allocation_limit);
            soft_allocation_accept_x = requested_soft_x != 0.0f
                ? shaped_x / requested_soft_x : (allocation_limit > 0.0f ? 1.0f : 0.0f);
            accepted_soft_maintenance *= soft_allocation_accept_x;
        }
        // 位置纠偏按当前误差的共同进度推进；只有当前双边背景支持的
        // 维护量独立保留，模型回退估计不能把静态自身相机响应当成豁免。
        // 靠近分轴死区时连续退出协调，让最后一轴继续收敛而非等待零请求。
        float position_accept_x = 1.0f;
        const float supported_maintenance_fraction = residual_role && background_role && nominal_request != 0.0f
            ? static_cast<float>(std::clamp(static_cast<double>(current_supported_maintenance_x) /
                nominal_request, 0.0, 1.0)) : 0.0f;
        const float protected_maintenance = accepted_maintenance_after_cap_x *
            transition_accept_x * supported_maintenance_fraction * soft_allocation_accept_x;
        const float position_x = shaped_x - protected_maintenance;
        const float reference_x = error_x;
        const float reference_y = error_y;
        if (coordinated_path && position_x * reference_x > 0.0f && shaped_y * reference_y > 0.0f) {
            const float progress = std::min(position_x / reference_x, shaped_y / reference_y);
            const auto axis_weight = [&](float error) {
                if (config.deadzone_pixels <= 0.0f) return 1.0f;
                // 近目标的一轴不再主导另一轴的进度：只有两轴都还有明显
                // 余量时才做同步。否则 Y 只剩几像素时会把 X 压到接近 0，
                // 表现为准星跟不上框/延迟后突然追。
                const float t = std::clamp(
                    (std::fabs(error) - 2.0f * config.deadzone_pixels) /
                        (6.0f * config.deadzone_pixels),
                    0.0f, 1.0f);
                return t * t * (3.0f - 2.0f * t);
            };
            const float weight = std::min(axis_weight(error_x), axis_weight(error_y));
            const float synchronized_x = position_x + weight * (reference_x * progress - position_x);
            shaped_y += weight * (reference_y * progress - shaped_y);
            position_accept_x = synchronized_x / position_x;
            shaped_x = synchronized_x + protected_maintenance;
            accepted_soft_maintenance = protected_maintenance +
                (accepted_soft_maintenance - protected_maintenance) * position_accept_x;
            // PI与M抵消时，缩小PI可能增大净请求；重新守同一共同额度。
            const float requested_x = shaped_x;
            limit_tracking_vector(shaped_x, shaped_y,
                config.max_counts_per_frame * target_transition_weight);
            const float accept = requested_x != 0.0f ? shaped_x / requested_x : 1.0f;
            accepted_soft_maintenance *= accept;
            soft_allocation_accept_x *= accept;
        }
        // 远Y接管额度同比作用于当前向量，不能让X先完成后再补Y。
        const float takeover_accept = std::fabs(shaped_y) > vertical_allowance
            ? vertical_allowance / std::fabs(shaped_y) : 1.0f;
        shaped_x *= takeover_accept;
        shaped_y *= takeover_accept;
        accepted_soft_maintenance *= takeover_accept;
        soft_allocation_accept_x *= takeover_accept;
        if (!residual_role && shaped_x != before_transition_x) {
            feedforward_x = std::clamp(feedforward_x +
                (shaped_x - before_transition_x) * anti_windup_alpha,
                -config.max_counts_per_frame, config.max_counts_per_frame);
        }
        if (shaped_y != before_transition_y) {
            feedforward_y = std::clamp(feedforward_y +
                (shaped_y - before_transition_y) * anti_windup_alpha,
                -kTrackingVerticalIntegralMaximumCounts, kTrackingVerticalIntegralMaximumCounts);
        }
        diagnostics.modelled_response_x_counts = accepted_soft_maintenance;
        const double floating_position_after = static_cast<double>(floating_position_before_cap) *
            (allocation_total_before_cap != 0.0f ? motion_compensated_x / allocation_total_before_cap : 1.0f) - error_direction_x * derivative_damping_x;
        // P与维护量一样使用最终分配阶段的份额。软区/接管削弱P不属于R拒收，
        // 否则尚无库存或反向误差时也会人为写入反向积分，抵消小幅预测纠偏。
        const float accepted_position_x = representable_float(floating_position_after)
            ? static_cast<float>(floating_position_after) * transition_accept_x * soft_x *
                soft_allocation_accept_x * position_accept_x : 0.0f;
        if (residual_role) {
            const float accepted_m = accepted_soft_maintenance;
            const float accepted_pi = shaped_x - accepted_m;
            model_residual_x.counts = static_cast<float>(std::clamp(
                static_cast<double>(model_residual_x.counts) +
                    (background_role
                        ? static_cast<double>(accepted_pi) - accepted_position_x - proposed_residual_counts
                        : static_cast<double>(accepted_pi) - residual_pi_request) * anti_windup_alpha,
                -static_cast<double>(config.max_counts_per_frame),
                static_cast<double>(config.max_counts_per_frame)));
            model_residual_x.float_total_rate = shaped_x / controller_dt;
            model_residual_x.float_nominal_rate = accepted_m / controller_dt;
            feedforward_x = dormant_legacy_integral;
        }

        model_residual_x.float_position_counts = accepted_position_x;
        model_residual_x.previous_source_p = proportional_x;
        shaper_initialized = true;
        if (y_filter_update == FilterUpdate::Reset) {
            residual_y = 0.0f;
        }
        // 输出时间域斜坡（设计文档“相邻帧向量变化”约束的实现）：只限制
        // 命令幅值的增长，减速、归零和换向仍立即生效，避免延迟制动造成过冲。
        // 增长上限按真实 dt 归一，不随采集率变化；0 表示关闭并保持原行为。
        const bool output_slew_enabled =
            config.output_slew_counts_per_second > 0.0f;
        const float output_slew_step = output_slew_enabled
            ? config.output_slew_counts_per_second * controller_dt : 0.0f;
        const auto ramp_output_axis = [&](float requested, float previous) {
            if (!output_slew_enabled || requested == previous) return requested;
            if (requested == 0.0f) return 0.0f;
            // 换向先归零再加速，不在同一帧跨过零点。
            if (previous != 0.0f && (requested > 0.0f) != (previous > 0.0f)) {
                return 0.0f;
            }
            if (std::fabs(requested) <= std::fabs(previous)) return requested;
            const float step = std::clamp(
                requested - previous, -output_slew_step, output_slew_step);
            return previous + step;
        };
        const float ramped_x = ramp_output_axis(shaped_x, previous_command_x);
        const float ramped_y = ramp_output_axis(shaped_y, previous_command_y);
        // 被斜坡拒绝的同向请求按既有 back-calculation 回写积分，避免饱和蓄积。
        if (!residual_role && ramped_x != shaped_x) {
            feedforward_x = std::clamp(feedforward_x +
                (ramped_x - shaped_x) * anti_windup_alpha,
                -config.max_counts_per_frame, config.max_counts_per_frame);
        }
        if (ramped_y != shaped_y) {
            feedforward_y = std::clamp(feedforward_y +
                (ramped_y - shaped_y) * anti_windup_alpha,
                -kTrackingVerticalIntegralMaximumCounts,
                kTrackingVerticalIntegralMaximumCounts);
        }
        shaped_x = ramped_x;
        shaped_y = ramped_y;
        diagnostics.desired_x_counts = shaped_x;
        diagnostics.filtered_x_counts = reported_filtered_x;
        diagnostics.shaped_x_counts = shaped_x;

        command.sequence = frame.sequence;
        command.captured_at = frame.captured_at;
        const int independently_rounded_x =
            static_cast<int>(std::lround(shaped_x));
        float quantized_x = shaped_x;
        // PI清理边界不继承上一段净请求的舍入差；本帧合法维护仍正常
        // 舍入并留下自己的新余数，下一步不再次丢失这份新请求。
        if (x_filter_update == FilterUpdate::Reset) {
            residual_x = 0.0f;
            quantization_request_direction_x = 0;
        }
        const bool quantization_residual_continuity_x = frame.lock_active &&
            (x_error_magnitude > config.deadzone_pixels || applied_maintenance_request_x != 0.0f) &&
            x_filter_update != FilterUpdate::Reset;
        const bool quantization_residual_eligible_x =
            frame.lock_active &&
            (x_error_magnitude > config.deadzone_pixels ||
             applied_maintenance_request_x != 0.0f) &&
            std::fabs(shaped_x) > 0.001f;
        if (quantization_residual_eligible_x) {
            const int request_direction = shaped_x > 0.0f ? 1 : -1;
            if (quantization_request_direction_x != 0 &&
                quantization_request_direction_x != request_direction) {
                residual_x = 0.0f;
            }
            quantization_request_direction_x = request_direction;
            diagnostics.residual_before_quantization_x_counts = residual_x;
            quantized_x += residual_x;
            command.dx_counts = static_cast<int>(std::lround(quantized_x));
            // 最近整数残余可能与新一帧请求异号，但它只是在同一连续请求中
            // 补回上一帧的舍入差。只有它将生成反向整数命令时才丢弃旧残余，
            // 并按当前净请求从零累计，避免旧余数单独造出反向命令。
            if (command.dx_counts != 0 &&
                command.dx_counts * shaped_x < 0.0f) {
                residual_x = 0.0f;
                quantization_request_direction_x = 0;
                diagnostics.residual_before_quantization_x_counts = 0.0f;
                quantized_x = shaped_x;
                command.dx_counts = independently_rounded_x;
            }
        } else {
            // 连续纠偏中的零请求间隙保留舍入差，但本帧不消费它。
            // 释放、失去纠偏资格或Reset仍清理；余数不能自行发命令。
            if (!quantization_residual_continuity_x) {
                residual_x = 0.0f;
                quantization_request_direction_x = 0;
            }
            diagnostics.residual_before_quantization_x_counts = 0.0f;
            command.dx_counts = independently_rounded_x;
        }
        // 无延迟 Y 的合法亚半 count 请求不能持续丢失后让 PI 代偿舍入误差。
        // 此处只守恒最近整数舍入差，不引入第二个积分器。
        float quantized_y = shaped_y;
        const bool quantization_residual_eligible_y =
            frame.lock_active &&
            std::fabs(error_y) > config.deadzone_pixels &&
            std::fabs(shaped_y) > 0.001f;
        if (quantization_residual_eligible_y) {
            quantized_y += residual_y;
            command.dy_counts = static_cast<int>(std::lround(quantized_y));
            if (command.dy_counts != 0 && command.dy_counts * shaped_y < 0.0f) {
                residual_y = 0.0f;
                quantized_y = shaped_y;
                command.dy_counts = static_cast<int>(std::lround(shaped_y));
            }
        } else {
            residual_y = 0.0f;
            command.dy_counts = static_cast<int>(std::lround(shaped_y));
        }
        const int quantized_command_y = command.dy_counts;
        const int quantized_command_x = command.dx_counts;
        limit_tracking_command(
            command.dx_counts, command.dy_counts,
            config.max_counts_per_frame);
        // 残余只表示最近整数舍入误差。二维安全域收缩了哪一轴，
        // 就丢弃该轴裁切差，不能把执行器饱和差伪装成量化库存。
        residual_x = quantization_residual_eligible_x
            ? (command.dx_counts == quantized_command_x
                ? quantized_x - static_cast<float>(quantized_command_x) : 0.0f)
            : (quantization_residual_continuity_x ? residual_x : 0.0f);
        if (command.dx_counts != quantized_command_x) {
            quantization_request_direction_x = 0;
        }
        residual_y = quantization_residual_eligible_y &&
                command.dy_counts == quantized_command_y
            ? quantized_y - static_cast<float>(quantized_command_y)
            : 0.0f;
        diagnostics.quantization_zero_x =
            command.dx_counts == 0 && std::fabs(shaped_x) > 0.001f;
        diagnostics.deadzone_quiet =
            x_error_magnitude <= config.deadzone_pixels &&
            vertical_error_magnitude <= config.deadzone_pixels &&
            command.dx_counts == 0 && command.dy_counts == 0;
        // 换向清理仍保留本帧原输出决议；但本帧已经形成的新向请求
        // 需要进入下一控制步的滤波状态，不能把合法更新连同旧记忆丢弃。
        if (x_filter_update == FilterUpdate::Reset) {
            filtered_x = desired_x * config.smoothing;
            tracking_filtered_integral_x =
                tracking_integral_input_x * config.smoothing;
            tracking_filtered_proportional_x =
                tracking_proportional_input_x * config.smoothing;
        }
        // 时间域输出斜坡按连续浮点状态推进：当单帧斜坡步长 < 1 count（如 140 counts/s @ 240Hz = 0.583）
        // 且本帧命令由常规亚像素量化产生时，保留连续 shaped_x/y 避免整数截断把斜坡反复打回 0/-1 造成死锁；
        // 若被后段安全/反向门强制改写，则回退为实际整数。已发库存记录仍严格写入实际整数脉冲。
        previous_command_x = command.dx_counts == quantized_command_x
            ? shaped_x : static_cast<float>(command.dx_counts);
        previous_command_y = command.dy_counts == quantized_command_y
            ? shaped_y : static_cast<float>(command.dy_counts);
        record_issued_command(
            frame, current_controller_at,
            static_cast<float>(command.dx_counts),
            static_cast<float>(command.dy_counts));
        return command.dx_counts != 0 || command.dy_counts != 0;
    }

    void update_prediction_y_observer(const AimFrame& frame, const Track& track,
            std::chrono::steady_clock::time_point at) noexcept {
        if (!frame_prediction_enabled) return;
        const float controller_dt = controller_at == std::chrono::steady_clock::time_point{}
            ? track.prediction_dt : clamp_delta_seconds(std::chrono::duration<double>(at-controller_at).count());
        auto delayed = delayed_issued_command(at);
        if (frame.external_motion.enabled && track.raw_observation_pair_valid) {
            const auto delay = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::duration<float>(config.control_delay_ms / 1000.0f));
            const auto external = external_motion_issued_sum(frame.external_motion,
                track.raw_previous_at - delay, frame.captured_at - delay);
            if (!external) return;
            const float source_dt = std::chrono::duration<float>(frame.captured_at - track.raw_previous_at).count();
            if (!std::isfinite(source_dt) || source_dt <= 0.0f) return;
            // 下方measurement单位为单controller_dt的counts；外部积分属于
            // 完整raw源帧对，先转为该控制步的等效量，不能混淆两个时域。
            delayed.second += static_cast<float>(external->second) * controller_dt / source_dt;
        }
        const float hold_band = std::max(kControllerIntegralMinimumErrorPixels, config.deadzone_pixels * 1.5f);
        const auto update_feedforward = [&](float base_error,
                                            float relative_velocity,
                                            float source_scale,
                                            float counts_per_pixel,
                                            float delayed_command,
                                            float observer_gain_per_second,
                                            float& feedforward,
                                            float& world_motion_measurement,
                                            bool& external_motion_evidence,
                                            bool precise_background, float background_measurement,
                                            float source_dt) {
            world_motion_measurement = 0.0f;
            if (frame_prediction_enabled &&
                !config.enable_delay_compensation) {
                // 无延迟向量时 prediction 只能按相对速度生成提前量；若再
                // 叠加基础速度前馈，同一相机运动会被两条路径重复补偿，
                // 静止归位会形成闭环极限环，因此只保留比例与整形。
                // 启用延迟补偿时 prediction 仅延伸其既有向量，基础 tracking
                // 前馈必须继续工作，否则开关 prediction 会直接造成严重滞后。
                feedforward *= std::exp(
                    -kControllerFeedforwardLeakPerSecond * controller_dt);
            } else if (track.predicted) {
                feedforward *= std::exp(
                    -kControllerFeedforwardLeakPerSecond * controller_dt);
            } else if (track.state != TrackState::CONFIRMED) {
                feedforward = 0.0f;
            } else {
                const float relative_motion_counts =
                    relative_velocity * source_scale * controller_dt *
                    counts_per_pixel * kControllerFeedforwardVelocityScale;
                const float measurement = precise_background
                    ? background_measurement : delayed_command + relative_motion_counts;
                const float measurement_dt = precise_background ? source_dt : controller_dt;
                world_motion_measurement = measurement;
                // 自身相机反馈必然与到期命令反向；相对运动仍与命令同向
                // 说明外部目标运动压过了反馈，可作为快速建立的因果证据。
                // 零命令后的滤波残余不满足此条件，不能误触发 Y prediction。
                if (std::fabs(delayed_command) > 0.001f &&
                    std::fabs(relative_motion_counts) >
                        kPredictionWorldMotionMinimumCounts &&
                    delayed_command * relative_motion_counts > 0.0f) {
                    external_motion_evidence = true;
                }
                const float alpha = 1.0f - std::exp(
                    -observer_gain_per_second *
                        measurement_dt);
                if (precise_background) {
                    // 在源时刻滤波控制请求率，避免把不同控制间隔的 counts 混存。
                    legacy_background_rate_x +=
                        (background_measurement / source_dt - legacy_background_rate_x) * alpha;
                    feedforward = legacy_background_rate_x * controller_dt;
                } else {
                    feedforward += (measurement - feedforward) * alpha;
                }
                // prediction 已经把准星推到人物前方后，目标停止帧不能继续
                // 保留旧的同向基础维持量，否则它会与返回基础点的比例项争抢
                // 方向，形成“经零反转”微抖。只在当前轴的世界运动测量已
                // 低于 prediction 噪声门槛时快速释放，tracking 配置的原路径不变。
                if (frame_prediction_enabled &&
                    config.enable_delay_compensation &&
                    std::fabs(measurement) <=
                        kPredictionWorldMotionMinimumCounts) {
                    feedforward *= std::exp(
                        -kPredictionWorldMotionReleasePerSecond *
                            measurement_dt);
                }
                // 只有相对速度已静止时，基础点反向才可视为真正归位。
                // 动态过冲仍交给前馈观测器判断，避免把相机反馈误当成目标反转。
                if (std::fabs(base_error) > hold_band &&
                    base_error * feedforward < 0.0f &&
                    std::fabs(measurement) < 0.80f) {
                    feedforward = 0.0f;
                }
                // 基础点在保持带内且相对速度朝向准星时，观测主要由相机
                // 执行旧命令造成。加速释放这部分残余，避免静止目标留下
                // 亚整数前馈而出现视觉往返；目标继续离开准星时不触发。
                if (std::fabs(base_error) <= hold_band &&
                    base_error * relative_velocity < 0.0f) {
                    feedforward *= std::exp(
                        -20.0f * measurement_dt);
                }
                feedforward = std::clamp(
                    feedforward,
                    -kControllerFeedforwardMaximumCounts,
                    kControllerFeedforwardMaximumCounts);
            }
        };
        update_feedforward((track.aim_y-frame.control_center_y)*frame.source_pixels_per_roi_pixel_y,
            track.vy, frame.source_pixels_per_roi_pixel_y, config.counts_per_pixel_y,
            delayed.second, kControllerFeedforwardObserverGainPerSecond, prediction_y_feedforward,
            prediction_y_measurement, prediction_external_motion_evidence_y, false, 0.0f, controller_dt);
    }

    bool control(const AimFrame& frame, const Track& track,
                 float base_x, float base_y,
                 float tracking_x, float tracking_y,
                 float aim_x, float aim_y,
                 float modelled_response_x_counts,
                 std::chrono::steady_clock::time_point current_controller_at,
                 AimControlDiagnostics& diagnostics,
                 AimCommand& command) noexcept {
        if (frame.lock_active && !track.predicted) {
            if (held_control_track_id != 0 && held_control_track_id != track.id) {
                target_transition_seconds = 0.0f;
                begin_vertical_takeover(current_controller_at);
                target_transition_at = current_controller_at;
                target_transition_gap = true;
            }
            held_control_track_id = track.id;
        }
        if (controller_track_id != track.id) {
            const bool previous_control_available = controller_has_history;
            reset_controller();
            controller_has_history = previous_control_available;
            controller_track_id = track.id;
        }
        diagnostics = {};
        diagnostics.evaluated = true;
        diagnostics.reverse_translation_raw_left_x_roi_pixels =
            track.horizontal_raw_left_motion_x;
        diagnostics.reverse_translation_raw_right_x_roi_pixels =
            track.horizontal_raw_right_motion_x;
        diagnostics.reverse_translation_raw_common_x_roi_pixels =
            common_edge_motion(
                track.horizontal_raw_left_motion_x,
                track.horizontal_raw_right_motion_x);
        diagnostics.reverse_translation_control_evidence_x =
            track.horizontal_control_translation_evidence_x;
        diagnostics.modelled_response_x_counts =
            modelled_response_x_counts;
        return control_tracking(frame, track, aim_x, aim_y,
            current_controller_at, diagnostics, command);
    }

    void reset_all() noexcept {
        activation_frame_seen = false;
        previous_frame_locked = false;
        held_control_track_id = 0;
        held_control_epoch = 0;
        target_transition_seconds = kTargetTransitionSeconds;
        target_transition_gap = false;
        vertical_takeover = {};
        controller_has_history = false;
        frame_prediction_enabled = false;
        prediction_source_gap_preserved = false;
        prediction_last_valid_source_at = {};
        prediction_policy_track_id = 0;
        prediction_policy_epoch = 0;
        tracks.clear();
        next_track_id = 1;
        last_sequence = 0;
        last_captured_at = {};
        last_control_at = {};
        selected_track_id = 0;
        leading_track_id = 0;
        leading_frames = 0;
        switch_cooldown = 0;
        lead_track_id = 0;
        lead_active = false;
        lead_axis_active_x = false;
        lead_axis_active_y = false;
        lead_ever_activated = false;
        lead_rearm_ready = true;
        prediction_pullback_hold_x = false;
        prediction_pullback_hold_y = false;
        prediction_pullback_direction_x = 0.0f;
        prediction_pullback_direction_y = 0.0f;
        prediction_pullback_hold_time_x = 0.0f;
        prediction_pullback_hold_time_y = 0.0f;
        lead_timing.reset();
        lead_direction_x = 0.0f;
        lead_direction_y = 0.0f;
        prediction_world_velocity_x = 0.0f;
        prediction_world_velocity_y = 0.0f;
        prediction_motion_candidate_x_seconds = 0.0f;
        prediction_motion_candidate_y_seconds = 0.0f;
        prediction_candidate_low_motion_x_frames = 0;
        prediction_candidate_low_motion_y_frames = 0;
        prediction_external_motion_evidence_x = false;
        prediction_world_interval_evidence = {};
            prediction_world_interval_position = 0.0f;
            prediction_world_interval_velocity = 0.0f;
        prediction_external_motion_evidence_y = false;
        prediction_offset_x = 0.0f;
        prediction_offset_y = 0.0f;
        prediction_control_offset_x = 0.0f;
        prediction_control_offset_y = 0.0f;
        prediction_pending_projection_x = 0.0f;
        prediction_opposite_public_brake_x_frames = 0;
        prediction_low_motion_x_frames = 0;
        prediction_low_motion_y_frames = 0;
        world_motion_measurement_x = 0.0f;
        world_motion_measurement_y = 0.0f;
        acquisition_range_radius = 0.0f;
        active_range_radius = 0.0f;
        range_locked = false;
        range_allows_control = false;
        reset_controller();
    }
};

const char* AimBackgroundMotionStatusName(AimBackgroundMotionStatus status) noexcept {
    switch (status) {
        case AimBackgroundMotionStatus::MISSING: return "MISSING";
        case AimBackgroundMotionStatus::WARMING: return "WARMING";
        case AimBackgroundMotionStatus::UNSUPPORTED: return "UNSUPPORTED";
        case AimBackgroundMotionStatus::INVALID_PAIR: return "INVALID_PAIR";
        case AimBackgroundMotionStatus::INVALID_GEOMETRY: return "INVALID_GEOMETRY";
        case AimBackgroundMotionStatus::FOREGROUND: return "FOREGROUND";
        case AimBackgroundMotionStatus::LOW_TEXTURE: return "LOW_TEXTURE";
        case AimBackgroundMotionStatus::INCONSISTENT: return "INCONSISTENT";
        case AimBackgroundMotionStatus::VALID: return "VALID";
        case AimBackgroundMotionStatus::ESTIMATION_FAILED: return "ESTIMATION_FAILED";
    }
    return "UNKNOWN";
}

const char* AimBackgroundMotionUseName(AimBackgroundMotionUse use) noexcept {
    switch (use) {
        case AimBackgroundMotionUse::NOT_EVALUATED: return "NOT_EVALUATED";
        case AimBackgroundMotionUse::MISSING: return "MISSING";
        case AimBackgroundMotionUse::INVALID: return "INVALID";
        case AimBackgroundMotionUse::PAIR_MISMATCH: return "PAIR_MISMATCH";
        case AimBackgroundMotionUse::SEMANTICS_MISMATCH: return "SEMANTICS_MISMATCH";
        case AimBackgroundMotionUse::OBSERVATION_UNAVAILABLE: return "OBSERVATION_UNAVAILABLE";
        case AimBackgroundMotionUse::CONSUMED: return "CONSUMED";
    }
    return "UNKNOWN";
}

const char* AimStatusName(AimStatus status) noexcept {
    switch (status) {
        case AimStatus::NOT_RUN: return "NOT_RUN";
        case AimStatus::SUCCESS: return "SUCCESS";
        case AimStatus::INVALID_INPUT: return "INVALID_INPUT";
        case AimStatus::TRACKING_FAILED: return "TRACKING_FAILED";
        case AimStatus::CONTROL_FAILED: return "CONTROL_FAILED";
    }
    return "UNKNOWN";
}

const char* AimReverseTranslationResetReasonName(
        AimReverseTranslationResetReason reason) noexcept {
    switch (reason) {
        case AimReverseTranslationResetReason::NONE: return "NONE";
        case AimReverseTranslationResetReason::CANDIDATE_INACTIVE:
            return "CANDIDATE_INACTIVE";
        case AimReverseTranslationResetReason::BASE_NOT_ALIGNED:
            return "BASE_NOT_ALIGNED";
        case AimReverseTranslationResetReason::PARTIAL_SEMANTICS:
            return "PARTIAL_SEMANTICS";
        case AimReverseTranslationResetReason::PREVIOUS_DIRECTION_PENDING:
            return "PREVIOUS_DIRECTION_PENDING";
        case AimReverseTranslationResetReason::ZERO_TRANSLATION:
            return "ZERO_TRANSLATION";
        case AimReverseTranslationResetReason::OPPOSING_TRANSLATION:
            return "OPPOSING_TRANSLATION";
        case AimReverseTranslationResetReason::WEAK_BUDGET_EXHAUSTED:
            return "WEAK_BUDGET_EXHAUSTED";
        case AimReverseTranslationResetReason::WEAK_WITHOUT_STRONG_HISTORY:
            return "WEAK_WITHOUT_STRONG_HISTORY";
    }
    return "UNKNOWN";
}

Aim::Aim(const AimConfig& config) : impl_(std::make_unique<Impl>(config)) {
    Log::register_module("aim", LogLevel::INFO);
    LOG_INFO(
        "aim",
        "Aim 已初始化: config_valid={}, prediction={}, delay_compensation={}, person_classes={}, head_classes={}",
        impl_->valid_config(), config.enable_prediction,
        config.enable_delay_compensation, config.person_class_ids.size(),
        config.head_class_ids.size());
}

Aim::~Aim() = default;
Aim::Aim(Aim&&) noexcept = default;
Aim& Aim::operator=(Aim&&) noexcept = default;

AimResult Aim::process(const AimFrame& frame) noexcept {
    if (impl_ && (frame.recoil_y_owned != impl_->recoil_y_owned || frame.recoil_y_owned)) {
        // 交接只清理Y执行记忆；跟踪、X积分及命令回执历史继续保留。
        impl_->filtered_y = impl_->shaped_y = impl_->feedforward_y = impl_->residual_y = 0.0f;
        impl_->previous_command_y = 0.0f;
        impl_->recoil_y_owned = frame.recoil_y_owned;
    }
    AimResult result;
    using clock = std::chrono::steady_clock;
    using milliseconds = std::chrono::duration<double, std::milli>;
    const auto invoked_at = clock::now();
    // 零值按公有契约取本次调用时刻；离线合成帧可能声明未来采集时刻，
    // 此时至少钳到 captured_at，保证控制时刻从不早于其观测。
    const auto control_at = frame.control_at == clock::time_point{}
        ? std::max(invoked_at, frame.captured_at) : frame.control_at;
    const char* invalid_reason = nullptr;
    if (!impl_) {
        invalid_reason = "Aim 实例无效";
    } else if (!impl_->valid_config()) {
        invalid_reason = "AimConfig 非法";
    } else if (frame.roi_width <= 0 || frame.roi_height <= 0) {
        invalid_reason = "ROI 尺寸非法";
    } else if (frame.sequence == 0) {
        invalid_reason = "sequence 为 0";
    } else if (frame.captured_at ==
               std::chrono::steady_clock::time_point{}) {
        invalid_reason = "captured_at 未设置";
    } else if (control_at < frame.captured_at) {
        invalid_reason = "control_at 早于 captured_at";
    } else if (!std::isfinite(frame.control_center_x) ||
               !std::isfinite(frame.control_center_y)) {
        invalid_reason = "控制中心不是有限值";
    } else if (!std::isfinite(frame.source_pixels_per_roi_pixel_x) ||
               !std::isfinite(frame.source_pixels_per_roi_pixel_y) ||
               frame.source_pixels_per_roi_pixel_x <= 0.0f ||
               frame.source_pixels_per_roi_pixel_y <= 0.0f) {
        invalid_reason = "ROI 到 source 的像素比例非法";
    } else if (frame.external_motion.enabled && !external_motion_issued_sum(frame.external_motion,
            frame.captured_at - std::max(
                std::chrono::duration_cast<clock::duration>(std::chrono::duration<float>(impl_->config.control_delay_ms / 1000.0f)),
                std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>(static_cast<double>(impl_->config.control_delay_ms) / 1000.0))),
            control_at)) {
        invalid_reason = "外部位移账本缺失或覆盖不足";
    } else if (!impl_->valid_frame_order(frame, control_at)) {
        invalid_reason = "帧序号或时间未严格递增";
    }
    if (invalid_reason) {
        result.status = AimStatus::INVALID_INPUT;
        if (impl_) {
            impl_->vertical_takeover.gap = true;
            impl_->log_status_transition(
                result.status, frame.sequence, invalid_reason);
        }
        return result;
    }

    const auto started = clock::now();
    try {
        const bool same_activation_epoch = impl_->held_control_epoch == frame.observation_epoch;
        const bool activation_edge = frame.lock_active &&
            ((same_activation_epoch && impl_->activation_frame_seen && !impl_->previous_frame_locked) ||
             (frame.ease_first_activation && (!impl_->activation_frame_seen || !same_activation_epoch)));
        if (!frame.lock_active || impl_->held_control_epoch != frame.observation_epoch) {
            impl_->held_control_track_id = 0;
            impl_->target_transition_seconds = kTargetTransitionSeconds;
            impl_->target_transition_gap = false;
            impl_->vertical_takeover = {};
        }
        if (activation_edge) {
            // 激活边沿独立于目标确认与controller重置：空拍不把重新接管变成冷启动。
            impl_->target_transition_seconds = 0.0f;
            impl_->begin_vertical_takeover(control_at);
            impl_->target_transition_at = control_at;
            impl_->target_transition_gap = true;
        }
        impl_->activation_frame_seen = true;
        impl_->previous_frame_locked = frame.lock_active;
        impl_->held_control_epoch = frame.observation_epoch;
        const auto observations = impl_->build_observations(frame);
        const auto observed = clock::now();
        impl_->update_tracks(observations, frame);
        const auto tracked = clock::now();
        Track* target = impl_->select_target(frame);
        result.acquisition_range_radius = impl_->acquisition_range_radius;
        result.active_range_radius = impl_->active_range_radius;
        result.range_locked = impl_->range_locked;
        result.range_allows_control = impl_->range_allows_control;
        const auto selected = clock::now();

        if (target && frame.external_motion.enabled && target->raw_observation_pair_valid &&
            !external_motion_issued_sum(frame.external_motion,
                target->raw_previous_at - std::chrono::duration_cast<clock::duration>(
                    std::chrono::duration<float>(impl_->config.control_delay_ms / 1000.0f)),
                frame.captured_at)) {
            // 当前执行库存覆盖不等于原始观测帧对覆盖。缺历史时不能让
            // observer跳过更新而继续以旧模型输出，X背景也不能补足Y账本。
            result.status = AimStatus::INVALID_INPUT;
            impl_->log_status_transition(result.status, frame.sequence, "外部位移原始帧对覆盖不足");
            impl_->vertical_takeover.gap = true;
            return result;
        }
        if (target) {
            const bool same_prediction_reference = impl_->config.enable_prediction &&
                frame.lock_active &&
                impl_->prediction_policy_track_id == target->id &&
                impl_->prediction_policy_epoch == frame.observation_epoch;
            const float previous_prediction_offset_x = impl_->prediction_offset_x;
            const float previous_prediction_offset_y = impl_->prediction_offset_y;
            impl_->prepare_prediction_policy(frame, *target);
            auto projection = impl_->projected_aim_point(frame, *target, control_at);
            if (impl_->config.enable_delay_compensation && impl_->frame_prediction_enabled &&
                !impl_->prediction_forecast_applied) {
                // 资格尚未提交前探时，基础反馈不能消费第二份raw delay偏移。
                projection.final_x = projection.delay_compensated_x = projection.base_x;
                projection.final_y = projection.delay_compensated_y = projection.base_y;
                projection.delay_x = projection.delay_y = 0.0f;
                projection.active = projection.delay_active = false;
            }
            if (same_prediction_reference) {
                // 来源估计可以失效；已公开参考仍须按原偏移预算回到当前基础点。
                // 统一提交覆盖资格撤销、重入和反向的提前返回，不延续旧世界运动。
                float committed_offset_x = previous_prediction_offset_x;
                float committed_offset_y = previous_prediction_offset_y;
                aim::detail::slew_prediction_offset(
                    projection.final_x - projection.base_x,
                    projection.final_y - projection.base_y,
                    projection.delay_x, projection.delay_y,
                    std::hypot(target->x2 - target->x1, target->y2 - target->y1),
                    impl_->config.max_prediction_lead_percent,
                    kPredictionOffsetMaximumSlewDiagonalsPerSecond,
                    target->prediction_dt, committed_offset_x, committed_offset_y);
                impl_->prediction_offset_x = committed_offset_x;
                impl_->prediction_offset_y = committed_offset_y;
                projection.final_x = projection.base_x + committed_offset_x;
                projection.final_y = projection.base_y + committed_offset_y;
                projection.active = std::hypot(committed_offset_x - projection.delay_x,
                    committed_offset_y - projection.delay_y) > 0.001f;
                impl_->prediction_forecast_applied = projection.active;
            }
            impl_->update_prediction_y_observer(frame, *target, control_at);
            result.has_target = true;
            result.target.track_id = target->id;
            result.target.state = target->state;
            result.target.x1 = target->x1;
            result.target.y1 = target->y1;
            result.target.x2 = target->x2;
            result.target.y2 = target->y2;
            result.target.matched_observation_valid =
                target->matched_observation_valid;
            result.target.matched_observation_x1 =
                target->matched_observation_x1;
            result.target.matched_observation_y1 =
                target->matched_observation_y1;
            result.target.matched_observation_x2 =
                target->matched_observation_x2;
            result.target.matched_observation_y2 =
                target->matched_observation_y2;
            result.target.matched_observation_head_only =
                target->matched_observation_head_only;
            result.target.matched_observation_aim_from_head =
                target->matched_observation_aim_from_head;
            result.target.base_aim_x = projection.base_x;
            result.target.base_aim_y = projection.base_y;
            result.target.delay_compensated_aim_x =
                projection.delay_compensated_x;
            result.target.delay_compensated_aim_y =
                projection.delay_compensated_y;
            // prediction 点与最终控制点保持同一坐标契约；基础点始终独立保留。
            result.target.prediction_aim_x = projection.final_x;
            result.target.prediction_aim_y = projection.final_y;
            result.target.aim_x = projection.final_x;
            result.target.aim_y = projection.final_y;
            result.target.velocity_x = target->vx;
            result.target.velocity_y = target->vy;
            result.target.lead_x = projection.final_x -
                projection.delay_compensated_x;
            result.target.lead_y = projection.final_y -
                projection.delay_compensated_y;
            result.target.delay_compensation_x = projection.delay_x;
            result.target.delay_compensation_y = projection.delay_y;
            result.target.delay_compensation_ms_x = projection.delay_active
                ? projection.delay_seconds_x * 1000.0f : 0.0f;
            result.target.delay_compensation_ms_y = projection.delay_active
                ? projection.delay_seconds_y * 1000.0f : 0.0f;
            result.target.delay_compensation_ms = projection.delay_active
                ? std::max(projection.delay_seconds_x,
                           projection.delay_seconds_y) * 1000.0f
                : 0.0f;
            result.target.observation_age_ms =
                projection.observation_age_seconds * 1000.0f;
            result.target.confidence = target->confidence;
            result.target.lead_active = projection.active;
            result.target.delay_compensation_active =
                projection.delay_active;
            result.target.predicted = target->predicted;
            if (impl_->range_allows_control) {
                result.has_command = impl_->control(
                    frame, *target,
                    projection.base_x,
                    projection.base_y,
                    projection.delay_compensated_x,
                    projection.delay_compensated_y,
                    projection.final_x, projection.final_y,
                    projection.modelled_response_x_counts,
                    control_at,
                    result.control,
                    result.command);
            } else {
                impl_->target_transition_gap = true;
                impl_->vertical_takeover.gap = true;
                impl_->reset_controller();
            }
        } else {
            impl_->target_transition_gap = true;
            impl_->vertical_takeover.gap = true;
            impl_->reset_controller();
        }
        const auto finished = clock::now();
        result.profile.observation_ms =
            std::chrono::duration_cast<milliseconds>(observed - started).count();
        result.profile.tracking_ms =
            std::chrono::duration_cast<milliseconds>(tracked - observed).count();
        result.profile.selection_ms =
            std::chrono::duration_cast<milliseconds>(selected - tracked).count();
        result.profile.control_ms =
            std::chrono::duration_cast<milliseconds>(finished - selected).count();
        result.profile.total_ms =
            std::chrono::duration_cast<milliseconds>(finished - started).count();
        result.status = AimStatus::SUCCESS;
        impl_->commit_frame_order(frame, control_at);
        impl_->log_status_transition(
            result.status, frame.sequence, "处理成功");
        LOG_TRACE("aim", "seq={} tracks={} target={} command={} total={:.3f}ms",
                  frame.sequence, impl_->tracks.size(), result.has_target,
                  result.has_command, result.profile.total_ms);
        return result;
    } catch (const std::exception& error) {
        impl_->reset_all();
        result.status = AimStatus::TRACKING_FAILED;
        impl_->log_status_transition(
            result.status, frame.sequence, error.what());
        return result;
    } catch (...) {
        impl_->reset_all();
        result.status = AimStatus::TRACKING_FAILED;
        impl_->log_status_transition(
            result.status, frame.sequence, "未知异常");
        return result;
    }
}

bool Aim::record_backend_completed_command(
        std::uint64_t sequence,
        std::chrono::steady_clock::time_point backend_completed_at,
        int dx_counts,
        int dy_counts) noexcept {
    return impl_ && impl_->record_backend_completed_command(
        sequence, backend_completed_at, dx_counts, dy_counts);
}

void Aim::reset() noexcept {
    if (impl_) impl_->reset_all();
}
