#ifndef AIM_H
#define AIM_H

#include <chrono>
#include <cstdint>
#include <memory>
#include <vector>

#include "detector/detector.h"
#include "aim/external_motion.h"

enum class AimStatus {
    NOT_RUN,
    SUCCESS,
    INVALID_INPUT,
    TRACKING_FAILED,
    CONTROL_FAILED,
};

const char* AimStatusName(AimStatus status) noexcept;

// X 反向共同平移驻留在本控制帧没有继续累计或被清零的直接原因。
// 该枚举只进入诊断报告，不参与控制分支；字符串名称是 Runtime schema
// 的稳定取值，便于正式脚本按原因计数而不复刻控制状态机。
enum class AimReverseTranslationResetReason {
    NONE,
    CANDIDATE_INACTIVE,
    BASE_NOT_ALIGNED,
    PARTIAL_SEMANTICS,
    PREVIOUS_DIRECTION_PENDING,
    ZERO_TRANSLATION,
    OPPOSING_TRANSLATION,
    WEAK_BUDGET_EXHAUSTED,
    WEAK_WITHOUT_STRONG_HISTORY,
};

const char* AimReverseTranslationResetReasonName(
    AimReverseTranslationResetReason reason) noexcept;

enum class TrackState {
    TENTATIVE,
    CONFIRMED,
    LOST,
};

struct AimConfig {
    std::vector<int> person_class_ids{0};
    std::vector<int> head_class_ids{1};
    float high_confidence = 0.25f;
    float low_confidence = 0.10f;
    int min_confirmed_hits = 2;
    int max_lost_frames = 8;
    float min_iou = 0.10f;
    float max_center_distance = 0.25f;
    float switch_margin = 0.20f;
    int switch_confirm_frames = 3;
    int switch_cooldown_frames = 5;
    // 相对 ROI 短边半径的百分比；100 表示半个短边。只约束目标获取、
    // 挑战者切换和鼠标命令，不裁剪 Detector 输入或停止轨迹状态更新。
    float acquisition_range_percent = 90.0f;
    float body_aim_height_ratio = 0.35f;
    // 身体框内基础瞄点的横向安全范围百分比；50 表示身体框中间 50%。
    float body_aim_range_percent = 50.0f;
    float deadzone_pixels = 1.5f;
    // 相对ROI短边半径的软化范围；0关闭。X进入当前目标安全内窗后才弱化。
    float soft_zone_radius_percent = 0.0f;
    float soft_zone_min_strength = 0.2f;
    float smoothing = 0.35f;
    float counts_per_pixel_x = 0.50f;
    float counts_per_pixel_y = 0.50f;
    float max_counts_per_frame = 50.0f;
    // 输出命令幅值的增长上限（counts/s），按真实控制时间归一；0 表示关闭并
    // 保持原“单帧内可到满幅”的行为。只限制增长，减速/归零立即生效，避免
    // 延迟制动造成过冲。用于把换目标、头身切换等大跳变摊成斜坡。
    float output_slew_counts_per_second = 0.0f;
    // 控制目标运动的延迟提前，可与 prediction 同时开启；不改变检测框或轨迹关联。
    // 关闭时基础控制仍按 control_delay_ms 核算已发命令的预计作用，不重复追赶旧画面。
    // 命令完成记录不是物理生效证明，基础记账仍依赖配置延迟与响应模型。
    bool enable_delay_compensation = false;
    // Aim 控制时刻之后未包含在 observation age 中的固定控制延迟，单位 ms。
    // 四种开关组合均使用此值核算自身命令；关闭目标提前不会将物理延迟视为零。
    float control_delay_ms = 0.0f;
    // observation age 与固定控制延迟之和的硬上限，单位 ms。
    float max_delay_compensation_ms = 16.0f;
    // 延迟补偿向量相对当前目标框对角线的最大百分比。
    float max_delay_compensation_percent = 15.0f;
    bool enable_prediction = false;
    // 预测提前向量相对当前目标框对角线的最大百分比。该值只限制预测层，
    // 不改变基础移动、观测或轨迹状态更新。
    float max_prediction_lead_percent = 35.0f;
    float predicted_gain = 0.50f;
    // 1 count 对应的主机像素数；0 表示按 1/counts_per_pixel_x 自动推导，默认 0.5215 兼容既有标定。
    float plant_source_pixels_per_count_x = 0.5215f;
    // Y 轴 1 count 对应的主机像素数；0 表示延续既有垂直 pending 模型，正数启用 Y 执行误差闭环。
    float plant_source_pixels_per_count_y = 0.0f;
    // 启用基于可靠背景光流的在线植物尺度自适应估计。
    bool adapt_plant_scale = false;
    // 按需开启 Y 轴有界预测（压枪持 Y 期间自动冻结为 0）。
    bool enable_vertical_prediction = false;
    // 光流短暂不可用（FOREGROUND/LOW_TEXTURE/INCONSISTENT <=150ms）时启用双轨世界速度备轨。
    bool enable_dual_track_world_velocity = false;
    // 预测建立所需同向运动证据时长（ms，默认 55ms，压缩原 150ms 建立期）。
    float prediction_establishment_ms = 55.0f;
    // 预测提前几何时域上限（ms，默认 32ms，解开原 16ms 硬截断）。
    float max_prediction_horizon_ms = 32.0f;
    // 新目标/重新按住接管时的起手过渡时长（ms，默认 100ms 保持既有契约，0=立即全速）。
    float target_transition_ms = 100.0f;
    // 压枪占Y期间的可选大死区低通Y纠偏（默认关闭以保持既有单测/默认契约；开启后应对高低差/下蹲/中后段微漂）。
    bool recoil_y_assist_enabled = false;
    float recoil_y_deadzone_pixels = 14.0f;
    float recoil_y_gain = 0.20f;
    float recoil_y_max_counts_per_frame = 2.0f;
    // 压枪占Y期间X轴双态跟枪/扫射转火自适应阈值与单帧限幅，联动 Schema 3 人手画像 slew_match_ratio。
    // 默认维持 3.0f 以保持历史 aim_tests 契约；生产配置可放宽至 6.5~8.0f 提升扫射转火跟手度。
    float recoil_x_transfer_threshold_pixels = 28.0f;
    float recoil_x_transfer_max_counts_per_frame = 3.0f;
    float recoil_human_slew_match_ratio = 1.0f;
    // 类人手运动学轨迹生成引擎（Schema 3）：默认关闭以保既有闭式像素单测零回归；App/default.ini 默认开启。
    bool human_trajectory_enabled = false;
    float human_tempo_scale = 1.0f;
    float human_arc_strength = 1.0f;
    float human_micro_jitter_scale = 1.0f;
    // 单点手枪三段式人类重瞄节奏（0-125ms 反应不应期 -> 横移松弛伴随 -> 急停制动窗短距微弧收拢）。
    bool pistol_three_stage_reaim_enabled = false;
};

// 背景测量只表示一对原始图像的 ROI 像素位移；真零与未测得严格分开。
enum class AimBackgroundMotionStatus {
    MISSING, WARMING, UNSUPPORTED, INVALID_PAIR, INVALID_GEOMETRY,
    FOREGROUND, LOW_TEXTURE, INCONSISTENT, VALID, ESTIMATION_FAILED,
};

const char* AimBackgroundMotionStatusName(AimBackgroundMotionStatus status) noexcept;

enum class AimBackgroundMotionUse {
    NOT_EVALUATED, MISSING, INVALID, PAIR_MISMATCH, SEMANTICS_MISMATCH,
    OBSERVATION_UNAVAILABLE, CONSUMED,
};

const char* AimBackgroundMotionUseName(AimBackgroundMotionUse use) noexcept;

struct AimBackgroundMotionX {
    AimBackgroundMotionStatus status = AimBackgroundMotionStatus::MISSING;
    std::uint64_t previous_sequence = 0;
    std::uint64_t sequence = 0;
    std::chrono::steady_clock::time_point previous_captured_at{};
    std::chrono::steady_clock::time_point captured_at{};
    // Runtime 在时间基准、源会话或 ROI 几何改变时更换 epoch。
    // Aim 只接受与目标原始边差分完全相同的帧对及 epoch。
    std::uint64_t observation_epoch = 0;
    float dx_roi_pixels = 0.0f;
    float min_response = 0.0f;
    float disagreement_roi_pixels = 0.0f;
    int usable_patch_count = 0;
};

struct AimFrame {
    // 部位偏好只影响瞄点比例，不改变目标选择、跟踪或开火许可。
    enum class PreferredPart { BODY, HEAD };
    // 控制模型既有的最大观测帧龄；调度等待不得越过模型可解释的时间范围。
    static constexpr std::chrono::milliseconds kObservationHorizon{100};
    std::uint64_t sequence = 0;
    std::chrono::steady_clock::time_point captured_at{};
    // 默认零值表示由 Aim 在处理时读取当前时刻（离线未来帧至少钳到
    // captured_at）。显式值必须不早于 captured_at，且随帧严格递增；
    // 轨迹 dt 仍按视频时间推进，控制整形和命令库存只使用该控制时间线。
    std::chrono::steady_clock::time_point control_at{};
    int roi_width = 0;
    int roi_height = 0;
    // 主机准星中心在当前检测 ROI 内的位置；允许位于 ROI 外。
    float control_center_x = 0.0f;
    float control_center_y = 0.0f;
    // 一个检测 ROI 像素对应的主机完整 FOV 像素数。
    float source_pixels_per_roi_pixel_x = 1.0f;
    float source_pixels_per_roi_pixel_y = 1.0f;
    // Runtime 在按住键且安全门允许物理控制时置 true。未按键仍持续完成
    // 观测、跟踪、预选和命令计算，只是不启用锁定后的动态收缩范围。
    bool lock_active = false;
    // 生产帧要求初始/完整reset后的首次获准接管也缓入；不授予输出许可。
    // 离线直接构造帧默认保留旧冷启动合同，生产组帧入口显式启用。
    bool ease_first_activation = false;
    // 普通压枪弹序持有Y；Runtime在共享输出锁内采样和复核所有权。
    bool recoil_y_owned = false;
    std::vector<Detection> detections;
    std::uint64_t observation_epoch = 0;
    AimBackgroundMotionX background_motion_x;
    // 完整后端完成事件快照：必须覆盖本次执行库存及选中目标的raw源帧对。
    // 调用方在唯一输出arbiter内复核revision后才可发送本帧命令；发生变化
    // 必须确认Aim零输出。外部事件不可再作为Aim自身command的完成回执。
    ExternalMotionWindow external_motion;
    // 附加在末尾，保持既有聚合初始化/离线调用兼容。
    PreferredPart preferred_part = PreferredPart::BODY;
    // 单发手枪三段式人类重瞄实时上下文（由 Runtime 填充；默认 false/-1 保留既有契约）。
    bool is_single_tap_pistol = false;
    bool is_pistol = false;
    bool is_fast_pistol = false;
    bool shot_fired_edge = false;
    bool cycle_moving = false;
    float time_to_next_shot_ms = -1.0f;
    // 狙击枪实时上下文（扩大 ROI 全对角获取半径、上胸高容错瞄点、无侧弧高带宽跟枪；默认 false 零回归）。
    bool is_sniper = false;
    // 爆头流轻狙（ssg08）与栓动狙击（awp/ssg08）分流上下文。
    bool is_headshot_sniper = false;
    bool is_bolt_sniper = false;
};

struct AimCommand {
    std::uint64_t sequence = 0;
    std::chrono::steady_clock::time_point captured_at{};
    int dx_counts = 0;
    int dy_counts = 0;
};

// 控制诊断只包含固定大小标量，用来解释“有目标但某轴停发”的具体阶段。
// 单位统一为 counts、秒或毫秒；该结构不参与控制决策，也不持有动态资源。
struct AimControlDiagnostics {
    bool evaluated = false;
    AimBackgroundMotionUse background_motion_use_x =
        AimBackgroundMotionUse::NOT_EVALUATED;
    float observer_camera_motion_x_source_pixels = 0.0f;
    float observer_target_velocity_x_counts_per_second = 0.0f;
    float controller_dt_ms = 0.0f;
    // 源观测误差产生的比例请求，也是残差积分的驱动。
    float proportional_x_counts = 0.0f;
    // 当前实际提交的执行时域比例请求，滤波、限幅和抗饱和之前，单位 counts。
    float execution_proportional_x_counts = 0.0f;
    // 本帧完整数值元组通过且实际使用残差角色；不是上一帧状态。
    bool residual_role_x = false;
    bool residual_background_role_x = false;
    // 本次执行误差实际使用的整段世界预览/未见命令库存，单位 counts。
    // 不等于本控制步长的维护请求，角色无效时两项均为零。
    double execution_world_preview_x_counts = 0.0;
    double execution_unseen_command_x_counts = 0.0;
    // 残差角色下为本帧抗饱和前的真实 R 请求；旧路径/早退仍保留旧积分快照语义。
    float feedforward_x_counts = 0.0f;
    float desired_before_reverse_x_counts = 0.0f;
    float desired_x_counts = 0.0f;
    // 本帧实际参与输出的 PI 份额：总量限幅后、导数扣减前。
    // 残差角色不再报告未消费的旧 eligibility 路径。
    float filtered_x_counts = 0.0f;
    // X 请求账本：按控制阶段只读快照，不参与决策。位置裁剪前总量与
    // 其中积分份额分开，避免把 eligible_filtered 误认为完整滤波状态。
    float history_adjusted_x_counts = 0.0f;
    float pre_eligibility_filtered_x_counts = 0.0f;
    float filtered_integral_x_counts = 0.0f;
    float target_motion_maintenance_x_counts = 0.0f;
    // source_pixels 只表示位移单位；现有斜率仍按原控制步长更新。
    float error_derivative_x_source_pixels_per_second = 0.0f;
    float opening_weight_x = 0.0f;
    bool filter_reset_x = false;
    float shaped_x_counts = 0.0f;
    float residual_before_quantization_x_counts = 0.0f;
    float delayed_command_x_counts = 0.0f;
    float pending_net_x_counts = 0.0f;
    float pending_absolute_x_counts = 0.0f;
    // tracking X 连续延迟诊断：modelled response 是总量限幅后实际采用的
    // 运动维护 M；与 filtered 相加得到导数扣减前总请求。phase command 是 source-time
    // opening 相位请求；consistency weight 为兼容旧 schema 保留。三者都
    // 不改写公开基础瞄点几何。
    float modelled_response_x_counts = 0.0f;
    // 当前线性请求实际消费的源相位项；残差角色不消费时为零。
    float observer_phase_command_x_counts = 0.0f;
    float observer_consistency_weight_x = 0.0f;
    // 以下 reverse_* 字段为报告 schema 兼容保留。反向门已由连续延迟
    // 模型替代，相关状态/布尔值恒为零；原始边运动和一致性字段仍用于
    // 解释观察器权重。
    float reverse_output_direction_x = 0.0f;
    float reverse_evidence_ratio_seconds_x = 0.0f;
    float reverse_position_ratio_seconds_x = 0.0f;
    float reverse_position_peak_error_x = 0.0f;
    float reverse_translation_seconds_x = 0.0f;
    // 当前相邻原始检测框左右边位移及其共同部分，单位为检测 ROI 像素；
    // 正负号沿 X 方向。control_evidence 是观察器消费的带符号无量纲
    // 一致性 [-1, 1]；gap 是兼容旧报告的恒零字段。
    float reverse_translation_raw_left_x_roi_pixels = 0.0f;
    float reverse_translation_raw_right_x_roi_pixels = 0.0f;
    float reverse_translation_raw_common_x_roi_pixels = 0.0f;
    float reverse_translation_control_evidence_x = 0.0f;
    float reverse_translation_gap_seconds_x = 0.0f;
    float reverse_deformation_seconds_x = 0.0f;
    float reverse_required_evidence_ratio_seconds_x = 0.0f;
    float reverse_required_position_ratio_seconds_x = 0.0f;
    float reverse_probe_direction_x = 0.0f;
    float reverse_probe_age_ms_x = 0.0f;
    AimReverseTranslationResetReason reverse_translation_reset_reason_x =
        AimReverseTranslationResetReason::NONE;
    bool pending_positive_x = false;
    bool pending_negative_x = false;
    bool reverse_candidate_x = false;
    bool reverse_previous_direction_pending_x = false;
    bool reverse_partial_semantics_transition_x = false;
    bool reverse_deformation_active_x = false;
    bool reverse_evidence_ready_x = false;
    bool reverse_translation_fresh_evidence_x = false;
    bool reverse_translation_ready_x = false;
    bool reverse_position_ready_x = false;
    bool reverse_position_improvement_reset_x = false;
    bool reverse_gate_blocked_x = false;
    bool reverse_probe_active_x = false;
    bool reverse_probe_limited_x = false;
    bool pending_inventory_hold_blocked_x = false;
    bool deadzone_quiet = false;
    bool shaper_direction_reset_x = false;
    bool post_alignment_sign_change_blocked_x = false;
    bool post_alignment_growth_limited_x = false;
    bool closing_response_tapered_x = false;
    bool integer_direction_blocked_x = false;
    bool command_sign_change_blocked_x = false;
    bool quantization_zero_x = false;
};

struct AimTargetSnapshot {
    std::uint64_t track_id = 0;
    TrackState state = TrackState::TENTATIVE;
    float x1 = 0.0f;
    float y1 = 0.0f;
    float x2 = 0.0f;
    float y2 = 0.0f;
    // 当前帧实际匹配到该轨迹的 Observation。它保留关联后的检测框与
    // head/body 语义，不参与轨迹、基础点或控制计算；预测续帧必须为 invalid。
    bool matched_observation_valid = false;
    float matched_observation_x1 = 0.0f;
    float matched_observation_y1 = 0.0f;
    float matched_observation_x2 = 0.0f;
    float matched_observation_y2 = 0.0f;
    bool matched_observation_head_only = false;
    bool matched_observation_aim_from_head = false;
    // base_aim_x 通常是当前 Track 框内的归一化锚点；部分身体观测使用
    // 当前稳定边与遮挡前宽度重建的身体比例点，并投影到当前可见安全窗。
    // 与 Track 内窗不相交时以当前可见窗为准；头部引导保持原比例语义。
    // 不消费历史 OLS X reference，也不读取 matched_observation 诊断副本。
    // base_aim_y 保留现有状态估计并始终位于目标框内。延迟补偿点只用于
    // 基础 tracking 的已测控制延迟；aim_* 是再应用 prediction 后的最终点。
    float base_aim_x = 0.0f;
    float base_aim_y = 0.0f;
    float delay_compensated_aim_x = 0.0f;
    float delay_compensated_aim_y = 0.0f;
    // 独立 prediction 瞄点：只表示 prediction 层生成的点，不回写基础 tracking 瞄点。
    float prediction_aim_x = 0.0f;
    float prediction_aim_y = 0.0f;
    float aim_x = 0.0f;
    float aim_y = 0.0f;
    // 速度单位为检测 ROI 像素/秒；实际提前向量已经包含帧龄、降权和距离限幅。
    float velocity_x = 0.0f;
    float velocity_y = 0.0f;
    float lead_x = 0.0f;
    float lead_y = 0.0f;
    float delay_compensation_x = 0.0f;
    float delay_compensation_y = 0.0f;
    // 分轴记录实际使用的几何投影时域，单位 ms。旧字段保留为两轴最大值，
    // 供既有报告读取方兼容；新诊断必须优先读取 x/y 字段。
    float delay_compensation_ms_x = 0.0f;
    float delay_compensation_ms_y = 0.0f;
    float delay_compensation_ms = 0.0f;
    float observation_age_ms = 0.0f;
    float confidence = 0.0f;
    bool lead_active = false;
    bool delay_compensation_active = false;
    bool predicted = false;
};

struct AimProfile {
    double observation_ms = 0.0;
    double tracking_ms = 0.0;
    double selection_ms = 0.0;
    double control_ms = 0.0;
    double total_ms = 0.0;
};

struct AimResult {
    AimStatus status = AimStatus::NOT_RUN;
    bool has_target = false;
    bool has_command = false;
    float acquisition_range_radius = 0.0f;
    float active_range_radius = 0.0f;
    bool range_locked = false;
    bool range_allows_control = false;
    AimTargetSnapshot target;
    AimControlDiagnostics control;
    AimCommand command;
    AimProfile profile;
};

class Aim {
public:
    explicit Aim(const AimConfig& config);
    ~Aim();

    Aim(const Aim&) = delete;
    Aim& operator=(const Aim&) = delete;
    Aim(Aim&&) noexcept;
    Aim& operator=(Aim&&) noexcept;

    AimResult process(const AimFrame& frame) noexcept;
    // Runtime 在 Mouse 后端返回后确认本帧的后端结果。成功发送传回原命令，
    // 安全门拒绝或后端失败传回 (0,0)。该时刻不是 protocol ACK
    // 或物理效果；延迟库存始终按控制起点 issued_at+D 预计作用，B不重新启动D。
    bool record_backend_completed_command(
        std::uint64_t sequence,
        std::chrono::steady_clock::time_point backend_completed_at,
        int dx_counts,
        int dy_counts) noexcept;
    void reset() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

#endif // AIM_H
