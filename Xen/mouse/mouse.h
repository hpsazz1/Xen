#ifndef MOUSE_H
#define MOUSE_H

#include <chrono>
#include <memory>
#include <array>
#include <cstdint>
#include <string>
#include <vector>

enum class MouseBackend {
    WIN32_SEND_INPUT,
    KMBOX_NET,
    MAKCU,
};

const char* MouseBackendName(MouseBackend backend) noexcept;

enum class MouseStatus {
    CLOSED,
    READY,
    DISABLED,
    INVALID_CONFIG,
    INVALID_COMMAND,
    CONNECTION_FAILED,
    SEND_FAILED,
    RESPONSE_TIMEOUT,
    INVALID_RESPONSE,
    OWNER_CONFLICT,
};

enum class InputMonitorStatus {
    CLOSED,
    // 输入 adapter 存在，但当前 API 无法证明完整键态快照是否有效。
    UNVERIFIED,
    WAITING,
    READY,
    STALE,
    FAILURE,
};

struct InputSnapshot {
    InputMonitorStatus status = InputMonitorStatus::CLOSED;
    // 仅当键态来自可排序的真实输入事实时为 true；链路状态本身不能
    // 推导按键释放。同一设备代际内 sequence 必须随新事实严格递增。
    bool state_valid = false;
    std::array<bool, 256> virtual_keys{};
    std::uint64_t sequence = 0;
};

const char* MouseStatusName(MouseStatus status) noexcept;

enum class MouseOutputOwnerScope {
    PRODUCTION,
    CURRENT_PROCESS_TEST,
};

// 跨进程独占 Mouse 输出所有权。生产 scope 使用当前用户 LocalAppData 固定
// 文件共享锁，并保留当前临时目录的旧版锁；旧版不同 TMP 的进程不参与新仲裁。
// 进程异常退出时 Windows 自动释放句柄，不发送任何清理命令。
class MouseOutputOwnerLease {
public:
    MouseOutputOwnerLease() noexcept;
    ~MouseOutputOwnerLease();

    MouseOutputOwnerLease(const MouseOutputOwnerLease&) = delete;
    MouseOutputOwnerLease& operator=(const MouseOutputOwnerLease&) = delete;

    bool acquire(MouseOutputOwnerScope scope,
                 const std::string& owner,
                 std::string& error) noexcept;
    void release() noexcept;
    bool held() const noexcept;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

struct MouseConfig {
    MouseBackend backend = MouseBackend::WIN32_SEND_INPUT;
    // 双重安全门：即使 Runtime 误发命令，未显式允许时也不能注入输入。
    bool allow_send_input = false;
    // KMBOX NET 凭据不提供可误用的设备默认值，选择该后端时必须显式填写。
    std::string kmbox_ip;
    int kmbox_port = 0;
    std::string kmbox_uuid;
    // 连接允许设备完成握手；热路径命令超时必须保持较短，避免长期阻塞 Pipeline。
    int kmbox_connect_timeout_ms = 1000;
    int kmbox_command_timeout_ms = 300;
    // MAKCU 只接受显式 COM 口；完整物理键鼠 streaming 固定使用 4 Mbps。
    std::string makcu_port;
    int makcu_baud_rate = 4000000;
    // 连接超时覆盖串口打开后的协议握手，命令超时覆盖每条 move 的写入与 ACK。
    int makcu_connect_timeout_ms = 1000;
    int makcu_command_timeout_ms = 300;
};

struct MouseMoveCommand {
    int dx_counts = 0;
    int dy_counts = 0;
};

struct MouseMoveReceipt {
    bool succeeded = false;
    // 后端同步调用返回前的本机完成时刻。Win32 只证明事件已插入输入流；
    // KMBOX/MAKCU 则还可能带独立 ACK，但都不能据此推导物理移动已出现。
    std::chrono::steady_clock::time_point backend_completed_at{};
    // 只表示后端收到了可与当前命令匹配的协议响应；不推导设备已执行，
    // 更不推导物理移动已在屏幕或传感器上出现。
    bool protocol_ack_received = false;
    std::chrono::steady_clock::time_point protocol_send_at{};
    std::chrono::steady_clock::time_point protocol_ack_received_at{};
    bool physical_effect_observed = false;
    std::chrono::steady_clock::time_point physical_effect_at{};

    // 供控制环估算设备中位生效时刻：具备有效发包前与 ACK 后时刻时取中点，
    // 否则回退到可用完成时刻（兼容 Win32 与离线假设备）。
    std::chrono::steady_clock::time_point estimated_effect_at() const noexcept {
        if (protocol_ack_received &&
            protocol_send_at != std::chrono::steady_clock::time_point{} &&
            protocol_ack_received_at >= protocol_send_at) {
            return protocol_send_at +
                (protocol_ack_received_at - protocol_send_at) / 2;
        }
        if (protocol_ack_received &&
            protocol_ack_received_at != std::chrono::steady_clock::time_point{}) {
            return protocol_ack_received_at;
        }
        return backend_completed_at;
    }

    operator bool() const noexcept { return succeeded; }
};

// KMBOX 专用：W=1, A=2, S=4, D=8。ACK 不代表游戏角色已停稳。
enum class KeyboardDisposition { UNSUPPORTED, REJECTED, ACKNOWLEDGED, APPLICATION_UNKNOWN };
struct KeyboardReceipt {
    KeyboardDisposition disposition = KeyboardDisposition::UNSUPPORTED;
    bool datagram_sent = false;
    std::chrono::steady_clock::time_point backend_completed_at{};
    std::chrono::steady_clock::time_point protocol_ack_received_at{};
};
// 软件左键状态独立于物理 monitor；ACK 仅证明协议响应，不证明游戏开火。
enum class ButtonDisposition { UNSUPPORTED, REJECTED, ACKNOWLEDGED, APPLICATION_UNKNOWN };
struct ButtonReceipt {
    ButtonDisposition disposition = ButtonDisposition::UNSUPPORTED;
    bool datagram_sent = false;
    std::chrono::steady_clock::time_point backend_completed_at{};
    std::chrono::steady_clock::time_point protocol_ack_received_at{};
    bool cleanup_required = false;
};
// 接收时间/本机序号只能排序收到的事实，不能证明UDP未丢包或游戏停稳。
// 反向同时按键保留原始mask；HID错误保留上次mask并使state_valid=false。
struct WasdEvent {
    std::uint8_t held_mask = 0;
    bool state_valid = false;
    std::uint64_t epoch = 0;
    std::uint64_t sequence = 0;
    std::int64_t received_at_steady_ns = 0;
};
struct WasdEventCursor { std::uint64_t epoch = 0; std::uint64_t sequence = 0; };
struct WasdEventBatch {
    std::array<WasdEvent, 64> events{};
    std::size_t count = 0;
    bool gap = false;
    bool subscribed = false;
};

// 原始 monitor 报告不是已标定的物理位移；同包按钮和坐标没有内部先后。
enum class InputMotionSemantics { UNVERIFIED, RELATIVE_COUNTS };
struct InputReportEvent {
    std::uint64_t epoch = 0;
    std::uint64_t sequence = 0;
    std::int64_t received_at_steady_ns = 0;
    bool state_valid = false;
    bool physical_source_verified = false;
    InputMotionSemantics motion_semantics = InputMotionSemantics::UNVERIFIED;
    std::uint8_t mouse_buttons = 0;
    std::uint8_t wasd_mask = 0;
    std::uint8_t keyboard_modifiers = 0;
    std::array<std::uint8_t, 10> keyboard_usages{};
    std::int16_t raw_x = 0;
    std::int16_t raw_y = 0;
    std::int16_t raw_wheel = 0;
    std::array<std::uint8_t, 20> raw_report{};
    std::size_t datagram_size = 0;
};
struct InputReportCursor { std::uint64_t epoch = 0; std::uint64_t sequence = 0; };
struct InputReportBatch {
    std::array<InputReportEvent, 256> events{};
    std::size_t count = 0;
    bool gap = false;
    std::uint64_t dropped_count = 0;
    bool subscribed = false;
    bool frozen = false;
    bool source_loss_verifiable = false;
    InputMonitorStatus status = InputMonitorStatus::CLOSED;
    std::uint64_t epoch = 0;
    std::uint64_t final_sequence = 0;
};

// 录制本机收到的输入与软件请求；回执只证明协议响应，不证明游戏执行。
struct MovementTraceEvent {
    enum class Kind { INPUT, MOVE, WHEEL, KEYBOARD, MASK };
    Kind kind = Kind::INPUT;
    std::int64_t at_ns = 0, completed_ns = 0;
    InputReportEvent input;
    int dx = 0, dy = 0, wheel = 0;
    std::uint8_t wasd = 0;
    bool space = false, ctrl = false, shift = false, masked = false, acknowledged = false;
    bool baseline = false;
};
struct MovementTraceBatch {
    std::vector<MovementTraceEvent> events;
    bool gap = false;
};

class IMouseController {
public:
    virtual ~IMouseController() = default;

    IMouseController(const IMouseController&) = delete;
    IMouseController& operator=(const IMouseController&) = delete;

    virtual bool open() noexcept = 0;
    virtual MouseMoveReceipt move(
        const MouseMoveCommand& command) noexcept = 0;
    // 设备滚轮单位，不隐式转换成跳跃键；不支持的后端明确失败。
    virtual MouseMoveReceipt scroll_wheel(int) noexcept { return {}; }
    // 非阻塞取得与当前鼠标输出后端绑定的物理键鼠状态；只有 state_valid
    // 快照可改变键态，status 只描述链路，不得被调用方猜测为全释放。
    virtual bool poll_input(InputSnapshot& snapshot) noexcept = 0;
    // 仅 MouseDeviceFactory 的跨进程 lease adapter 在成功 open 后返回 true；
    // 测试 fake 默认 false，不能用调用方布尔声明冒充生产独占事实。
    virtual bool output_owner_exclusive() const noexcept { return false; }
    // 协议能力不是固件/游戏停稳验证。生产调用必须另有上层验收与许可。
    virtual bool supports_wasd_keyboard() const noexcept { return false; }
    virtual bool supports_left_button() const noexcept { return false; }
    virtual ButtonReceipt set_right_button(bool) noexcept { return {}; }
    virtual KeyboardReceipt set_space_key(bool) noexcept { return {}; }
    // 仅软件 Left Ctrl；不屏蔽物理修饰键，统一键盘清理负责释放。
    virtual bool supports_left_ctrl_key() const noexcept { return false; }
    virtual KeyboardReceipt set_left_ctrl_key(bool) noexcept { return {}; }
    // 仅软件 Left Shift；与 Ctrl/WASD/Space 共享报告及清理责任。
    virtual bool supports_left_shift_key() const noexcept { return false; }
    virtual KeyboardReceipt set_left_shift_key(bool) noexcept { return {}; }
    // 左右软件按钮共享故障与清理责任；不能用一侧 up 隐藏另一侧未确认释放。
    virtual bool left_button_faulted() const noexcept { return false; }
    virtual bool left_button_cleanup_required() const noexcept { return false; }
    virtual ButtonReceipt set_left_button(bool) noexcept { return {}; }
    virtual KeyboardReceipt set_wasd_keyboard(std::uint8_t) noexcept { return {}; }
    virtual KeyboardReceipt set_wasd_mask(std::uint8_t, bool) noexcept { return {}; }
    virtual KeyboardReceipt cleanup_wasd_keyboard() noexcept { return {}; }
    virtual bool set_wasd_event_subscription(bool) noexcept { return false; }
    virtual bool read_wasd_events(WasdEventCursor&, WasdEventBatch& batch) noexcept {
        batch = {}; return false;
    }
    // 单一采集owner，独立游标可重复读取；false/freeze固定尾水位并保留可读数据。
    virtual bool set_input_report_subscription(bool) noexcept { return false; }
    virtual bool freeze_input_reports() noexcept { return false; }
    virtual bool read_input_reports(InputReportCursor&, InputReportBatch& batch) noexcept {
        batch = {}; return false;
    }
    // 独立于训练归档的实时小环，停止/冻结归档不撤销身法监听。
    virtual bool set_movement_report_subscription(bool) noexcept { return false; }
    virtual bool read_movement_reports(InputReportCursor&, InputReportBatch& batch) noexcept {
        batch = {}; return false;
    }
    virtual void close() noexcept = 0;
    // 被动独立录制，不占用输入订阅；结束后仍可消费队尾，gap 表示本机记录不完整。
    virtual bool begin_movement_trace() noexcept { return false; }
    virtual bool read_movement_trace(MovementTraceBatch& batch) noexcept {
        batch = {}; return false;
    }
    virtual void end_movement_trace() noexcept {}
    virtual MouseStatus status() const noexcept = 0;
    virtual std::string last_error() const = 0;

    // 追加到既有虚函数之后，避免改变原有调用顺序。主键盘 3 参与统一报告、独占和清理。
    virtual bool supports_digit3_key() const noexcept { return false; }
    virtual KeyboardReceipt set_digit3_key(bool) noexcept { return {}; }
    // 键盘热路径专用环形事件流，与 input_reports_ / movement_reports_ 互不冲突。
    virtual bool set_keyboard_report_subscription(bool) noexcept { return false; }
    virtual bool read_keyboard_reports(InputReportCursor&, InputReportBatch& batch) noexcept {
        batch = {}; return false;
    }
    // 原子更新组合软件键态（WASD/Space/Ctrl/Shift），避免跳投时多包拆分引发竞态丢跳。
    virtual bool supports_atomic_keyboard_state() const noexcept { return false; }
    virtual KeyboardReceipt set_keyboard_state(
            std::uint8_t wasd_mask, bool space, bool left_ctrl, bool left_shift) noexcept {
        auto r = set_wasd_keyboard(wasd_mask);
        if (r.disposition != KeyboardDisposition::ACKNOWLEDGED) return r;
        r = set_space_key(space);
        if (r.disposition != KeyboardDisposition::ACKNOWLEDGED) return r;
        if (supports_left_ctrl_key()) {
            r = set_left_ctrl_key(left_ctrl);
            if (r.disposition != KeyboardDisposition::ACKNOWLEDGED) return r;
        }
        if (supports_left_shift_key()) {
            r = set_left_shift_key(left_shift);
        }
        return r;
    }

protected:
    IMouseController() = default;
};

class MouseDeviceFactory {
public:
    static std::unique_ptr<IMouseController> create(
        const MouseConfig& config,
        MouseOutputOwnerScope owner_scope =
            MouseOutputOwnerScope::PRODUCTION) noexcept;

private:
    MouseDeviceFactory() = delete;
};

#endif // MOUSE_H
