#ifndef RECOIL_CONFIG_H
#define RECOIL_CONFIG_H
#include <string>
#include "recoil/recoil.h"

inline constexpr double kRecoilCrouchScaleMin = 0.50;
inline constexpr double kRecoilCrouchScaleMax = 1.00;
inline constexpr int kRecoilCrouchVirtualKeyDefault = 0xA2; // VK_LCONTROL

// 常用强度属于编辑草稿；Runtime只读取活动索引中武器、输入路径与灵敏度匹配的已校准版本。
struct RecoilConfig {
    bool enabled = false;
    bool mixed_aim = false;
    int hold_virtual_key = 0;
    std::string profile_directory = "cache/recoil/profiles";
    // 兼容既有配置与校准归档的可选元数据，不参与生产曲线匹配。
    std::string game_build, conditions;
    std::string input_path = "kmbox_net";
    double sensitivity = 0;
    std::string fire_mode = "automatic";
    // 历史配置/归档兼容字段；不再对Aim逐帧输出追加滚动累计额度。
    int budget_window_ms = 16;
    // 历史归档兼容字段，普通Recoil不再据此读取或判断视觉许可。
    int max_observation_age_ms = 50;
    // 实局可分析日志：开启后自动将每轮压枪的逐条指令批次落盘到 archive_directory。
    bool archive_enabled = false;
    std::string archive_directory = "logs/recoil";
    // Schema 2 人手画像零均值位移守恒微拟人整形（仅作用于普通运行的高密度曲线，校准模式自动关闭）。
    bool humanize_enabled = false;
    // 蹲姿感知自适应缩放（基于物理键态读回与小数残差守恒，校准模式自动关闭）。
    bool crouch_scale_enabled = false;
    double crouch_scale = 0.85;
    int crouch_virtual_key = kRecoilCrouchVirtualKeyDefault;
};
#endif
