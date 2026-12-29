#ifndef AIM_CONFIG_INTERNAL_H
#define AIM_CONFIG_INTERNAL_H

#include "aim/aim.h"

#include <cmath>

namespace aim::detail {

// 配置文件保存、Runtime 启动和 Aim 热路径必须共享同一套数值契约，避免配置先被
// 接受、随后又在逐帧处理时失败。这里仅校验算法实际消费的范围，不引入设备策略。
inline bool valid_aim_config(const AimConfig& config) noexcept {
    return std::isfinite(config.high_confidence) &&
           std::isfinite(config.low_confidence) &&
           config.high_confidence >= config.low_confidence &&
           config.low_confidence >= 0.0f &&
           config.high_confidence <= 1.0f &&
           config.min_confirmed_hits > 0 && config.max_lost_frames >= 0 &&
           std::isfinite(config.min_iou) &&
           config.min_iou >= 0.0f && config.min_iou <= 1.0f &&
           std::isfinite(config.max_center_distance) &&
           config.max_center_distance > 0.0f &&
           std::isfinite(config.switch_margin) &&
           config.switch_margin >= 0.0f && config.switch_margin < 1.0f &&
           config.switch_confirm_frames > 0 &&
           config.switch_cooldown_frames >= 0 &&
           std::isfinite(config.acquisition_range_percent) &&
           config.acquisition_range_percent >= 5.0f &&
           config.acquisition_range_percent <= 150.0f &&
           std::isfinite(config.body_aim_height_ratio) &&
           config.body_aim_height_ratio >= 0.0f &&
           config.body_aim_height_ratio <= 1.0f &&
           std::isfinite(config.body_aim_range_percent) &&
           config.body_aim_range_percent >= 1.0f &&
           config.body_aim_range_percent <= 100.0f &&
           std::isfinite(config.deadzone_pixels) &&
           config.deadzone_pixels >= 0.0f &&
           std::isfinite(config.soft_zone_radius_percent) &&
           config.soft_zone_radius_percent >= 0.0f && config.soft_zone_radius_percent <= 100.0f &&
           std::isfinite(config.soft_zone_min_strength) &&
           config.soft_zone_min_strength >= 0.0f && config.soft_zone_min_strength <= 1.0f &&
           std::isfinite(config.smoothing) &&
           config.smoothing >= 0.0f && config.smoothing <= 1.0f &&
           std::isfinite(config.counts_per_pixel_x) &&
           config.counts_per_pixel_x > 0.0f &&
           std::isfinite(config.counts_per_pixel_y) &&
           config.counts_per_pixel_y > 0.0f &&
           std::isfinite(config.max_counts_per_frame) &&
           config.max_counts_per_frame > 0.0f &&
           std::isfinite(config.output_slew_counts_per_second) &&
           config.output_slew_counts_per_second >= 0.0f &&
           config.output_slew_counts_per_second <= 5000.0f &&
           std::isfinite(config.target_transition_ms) &&
           config.target_transition_ms >= 0.0f &&
           config.target_transition_ms <= 500.0f &&
           std::isfinite(config.control_delay_ms) &&
           config.control_delay_ms >= 0.0f &&
           config.control_delay_ms <= 100.0f &&
           std::isfinite(config.max_delay_compensation_ms) &&
           config.max_delay_compensation_ms >= 0.0f &&
           config.max_delay_compensation_ms <= 100.0f &&
           config.control_delay_ms <= config.max_delay_compensation_ms &&
           std::isfinite(config.max_delay_compensation_percent) &&
           config.max_delay_compensation_percent >= 1.0f &&
           config.max_delay_compensation_percent <= 50.0f &&
           std::isfinite(config.max_prediction_lead_percent) &&
           config.max_prediction_lead_percent >= 1.0f &&
           config.max_prediction_lead_percent <= 50.0f &&
           std::isfinite(config.predicted_gain) &&
           config.predicted_gain >= 0.0f && config.predicted_gain <= 1.0f &&
           std::isfinite(config.plant_source_pixels_per_count_x) &&
           config.plant_source_pixels_per_count_x >= 0.0f &&
           config.plant_source_pixels_per_count_x <= 20.0f &&
           std::isfinite(config.plant_source_pixels_per_count_y) &&
           config.plant_source_pixels_per_count_y >= 0.0f &&
           config.plant_source_pixels_per_count_y <= 20.0f &&
           std::isfinite(config.prediction_establishment_ms) &&
           config.prediction_establishment_ms >= 5.0f &&
           config.prediction_establishment_ms <= 500.0f &&
           std::isfinite(config.max_prediction_horizon_ms) &&
           config.max_prediction_horizon_ms >= 1.0f &&
           config.max_prediction_horizon_ms <= 100.0f &&
           std::isfinite(config.recoil_y_deadzone_pixels) &&
           config.recoil_y_deadzone_pixels >= 2.0f &&
           config.recoil_y_deadzone_pixels <= 120.0f &&
           std::isfinite(config.recoil_y_gain) &&
           config.recoil_y_gain >= 0.0f && config.recoil_y_gain <= 1.0f &&
           std::isfinite(config.recoil_y_max_counts_per_frame) &&
           config.recoil_y_max_counts_per_frame >= 0.0f &&
           config.recoil_y_max_counts_per_frame <= 10.0f &&
           std::isfinite(config.recoil_x_transfer_threshold_pixels) &&
           config.recoil_x_transfer_threshold_pixels >= 5.0f &&
           config.recoil_x_transfer_threshold_pixels <= 200.0f &&
           std::isfinite(config.recoil_x_transfer_max_counts_per_frame) &&
           config.recoil_x_transfer_max_counts_per_frame >= 1.0f &&
           config.recoil_x_transfer_max_counts_per_frame <= 50.0f &&
           std::isfinite(config.recoil_human_slew_match_ratio) &&
           config.recoil_human_slew_match_ratio >= 0.5f &&
           config.recoil_human_slew_match_ratio <= 2.0f &&
           std::isfinite(config.human_tempo_scale) &&
           config.human_tempo_scale >= 0.5f &&
           config.human_tempo_scale <= 2.0f &&
           std::isfinite(config.human_arc_strength) &&
           config.human_arc_strength >= 0.0f &&
           config.human_arc_strength <= 2.0f &&
           std::isfinite(config.human_micro_jitter_scale) &&
           config.human_micro_jitter_scale >= 0.0f &&
           config.human_micro_jitter_scale <= 2.0f;
}

} // namespace aim::detail

#endif // AIM_CONFIG_INTERNAL_H
