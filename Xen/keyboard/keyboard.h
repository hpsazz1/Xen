#ifndef KEYBOARD_H
#define KEYBOARD_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "mouse/mouse.h"

enum class KeyboardStatus {
    CLOSED,
    READY,
    FAILURE,
};

enum class KeyboardEventType {
    AIM_HOLD_CHANGED,
    EMERGENCY_STOP,
    RUNTIME_TOGGLE,
    DEBUG_TEST,
    ANOMALY_MARK,
    GRENADE_MENU,
    GRENADE_ALIGN,
    GRENADE_THROW,
    GRENADE_CANCEL,
};

struct KeyboardConfig {
    std::vector<int> aim_hold_virtual_keys{0x02};  // VK_RBUTTON
    std::vector<int> emergency_virtual_keys{0x23}; // VK_END
    std::vector<int> runtime_toggle_virtual_keys{0x77}; // VK_F8
    bool debug_test_enabled = false;
    std::vector<int> debug_test_virtual_keys{};
    std::vector<int> anomaly_mark_virtual_keys{0x78}; // VK_F9，仅标记诊断
    bool grenade_assist_enabled = false;
    std::vector<int> grenade_menu_virtual_keys{}; // 旧配置兼容槽；菜单热键由主机OBS插件持有。
    std::vector<int> grenade_align_virtual_keys{0x26}; // VK_UP，按下后对齐。
    std::vector<int> grenade_throw_virtual_keys{0x28}; // VK_DOWN，按下后投掷一次。
    std::vector<int> grenade_cancel_virtual_keys{0x25,0x64}; // VK_LEFT/VK_NUMPAD4，对齐/投掷中取消，空闲切回自动推荐。
    bool movement_assist_enabled = false;
    std::vector<int> movement_assist_virtual_keys{0x12}; // VK_MENU(Alt)，脱离鼠标防握鼠抖偏；持刀单击启停，掉血/手动键/切枪/再按即停。
};

// 空集合表示该功能未绑定；集合内任意键均可生效。所有已启用的全局语义
// 必须互斥，避免一次按键同时改变运行生命周期和物理输出安全状态。
inline bool valid_keyboard_config(const KeyboardConfig& config) noexcept {
    std::array<bool, 256> assigned{};
    const auto claim = [&](const std::vector<int>& virtual_keys) {
        for (const int virtual_key : virtual_keys) {
            if (virtual_key < 1 || virtual_key > 0xFF ||
                assigned[static_cast<std::size_t>(virtual_key)]) {
                return false;
            }
            assigned[static_cast<std::size_t>(virtual_key)] = true;
        }
        return true;
    };
    for (const int key : config.debug_test_virtual_keys) {
        if (key == 1 || key == 0x57 || key == 0x41 || key == 0x53 || key == 0x44)
            return false; // 调试启动键不能兼作左键测试动作。
    }
    for (const int key : config.anomaly_mark_virtual_keys) {
        if (key == 1 || key == 'W' || key == 'A' || key == 'S' || key == 'D') return false;
    }
    for (const int key : config.movement_assist_virtual_keys) {
        if (key == 1 || key == 'W' || key == 'A' || key == 'S' || key == 'D') return false;
    }
    if (!claim(config.aim_hold_virtual_keys) ||
        !claim(config.emergency_virtual_keys) ||
        !claim(config.runtime_toggle_virtual_keys) ||
        !claim(config.anomaly_mark_virtual_keys)) return false;
    if (config.debug_test_enabled && !claim(config.debug_test_virtual_keys)) return false;
    if (config.grenade_assist_enabled &&
        (!claim(config.grenade_align_virtual_keys) ||
         !claim(config.grenade_throw_virtual_keys) ||
         !claim(config.grenade_cancel_virtual_keys))) return false;
    if (config.movement_assist_enabled && !claim(config.movement_assist_virtual_keys)) return false;
    // 未启用功能只校验各绑定自身键值和重复，草稿不占用其他功能按键。
    if (!config.debug_test_enabled) {
        assigned.fill(false);
        if (!claim(config.debug_test_virtual_keys)) return false;
    }
    if (!config.grenade_assist_enabled) {
        for (const auto* keys : {&config.grenade_align_virtual_keys,
                                &config.grenade_throw_virtual_keys,
                                &config.grenade_cancel_virtual_keys}) {
            assigned.fill(false);
            if (!claim(*keys)) return false;
        }
    }
    if (!config.movement_assist_enabled) {
        assigned.fill(false);
        if (!claim(config.movement_assist_virtual_keys)) return false;
    }
    return true;
}

struct KeyboardEvent {
    KeyboardEventType type = KeyboardEventType::AIM_HOLD_CHANGED;
    bool active = false;
};

// 一次轮询同时发布语义按键事件与独立输入健康。events 只来自新输入
// 事实；健康变坏不会伪造 release 或 emergency key。
struct KeyboardPollResult {
    std::vector<KeyboardEvent> events;
    InputMonitorStatus monitor_status = InputMonitorStatus::CLOSED;
    bool input_healthy = false;
    bool new_input_fact = false;
    std::uint64_t sequence = 0;
    // 仅供配置捕获读取；有效性沿用完整后端输入健康，不产生输出许可。
    std::array<bool, 256> capture_virtual_keys{};
    bool capture_state_valid = false;
};

class KeyboardListener {
public:
    explicit KeyboardListener(const KeyboardConfig& config);
    KeyboardListener(const KeyboardConfig& config,
                     std::shared_ptr<IMouseController> device);
    ~KeyboardListener();

    KeyboardListener(const KeyboardListener&) = delete;
    KeyboardListener& operator=(const KeyboardListener&) = delete;
    KeyboardListener(KeyboardListener&&) noexcept;
    KeyboardListener& operator=(KeyboardListener&&) noexcept;

    bool open() noexcept;
    KeyboardPollResult poll() noexcept;
    void close() noexcept;
    KeyboardStatus status() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

#endif // KEYBOARD_H
