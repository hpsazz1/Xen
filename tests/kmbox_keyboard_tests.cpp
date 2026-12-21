#define NOMINMAX
#define WIN32_LEAN_AND_MEAN

#include <WinSock2.h>
#include <WS2tcpip.h>

#ifdef ERROR
#undef ERROR
#endif

#include "log/log.h"
#include "mouse/kmbox_net_internal.h"
#include "mouse/mouse.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <iostream>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

constexpr std::uint32_t kConnectCommand = 0xaf3c2828U;
constexpr std::uint32_t kMouseMoveCommand = 0xaede7345U;
constexpr std::uint32_t kMonitorCommand = 0x27388020U;
constexpr std::size_t kHeaderBytes = 16;
constexpr std::size_t kMovePacketBytes = 72;
constexpr std::uint8_t kMakcuFrameStart = 0x50U;
constexpr std::uint8_t kMakcuMoveCommand = 0x0dU;
constexpr std::uint8_t kMakcuBaudCommand = 0xb1U;

int failures = 0;

void expect(bool condition, const std::string& message) {
    if (condition) return;
    ++failures;
    std::cerr << "[失败] " << message << '\n';
}

std::unique_ptr<IMouseController> create_test_mouse(
        const MouseConfig& config) {
    return MouseDeviceFactory::create(
        config, MouseOutputOwnerScope::CURRENT_PROCESS_TEST);
}

void test_win32_input_stays_unverified_without_owned_source() {
    MouseConfig config;
    config.backend = MouseBackend::WIN32_SEND_INPUT;
    config.allow_send_input = false;
    auto mouse = create_test_mouse(config);
    expect(mouse && mouse->open(),
           "Win32 输出 adapter 必须能在物理输出禁用态打开");
    expect(!mouse->supports_digit3_key() &&
        mouse->set_digit3_key(true).disposition == KeyboardDisposition::UNSUPPORTED,
        "其他后端不得把主键盘数字 3 替换为虚拟按键");
    expect(!mouse->supports_left_ctrl_key() &&
        mouse->set_left_ctrl_key(true).disposition == KeyboardDisposition::UNSUPPORTED,
        "不支持Ctrl的后端不得换键或假成功");
    expect(!mouse->supports_left_shift_key() &&
        mouse->set_left_shift_key(true).disposition == KeyboardDisposition::UNSUPPORTED,
        "不支持Shift的后端不得换键或假成功");
    expect(!mouse->supports_wasd_keyboard() &&
        mouse->set_wasd_keyboard(1).disposition == KeyboardDisposition::UNSUPPORTED &&
        !mouse->set_wasd_event_subscription(true),
        "非 KMBOX 后端必须显式不支持键盘能力，不能假成功");
    InputSnapshot first;
    InputSnapshot second;
    expect(mouse && mouse->poll_input(first) && mouse->poll_input(second) &&
               first.status == InputMonitorStatus::UNVERIFIED &&
               second.status == InputMonitorStatus::UNVERIFIED &&
               !first.state_valid && !second.state_valid &&
               first.sequence == 0 && second.sequence == 0,
           "GetAsyncKeyState 不得被包装成可验证的完整键态或推进事实序号");
}

std::uint32_t read_u32_le(const std::uint8_t* input) noexcept {
    return static_cast<std::uint32_t>(input[0]) |
           (static_cast<std::uint32_t>(input[1]) << 8U) |
           (static_cast<std::uint32_t>(input[2]) << 16U) |
           (static_cast<std::uint32_t>(input[3]) << 24U);
}

void write_u32_le(std::uint8_t* output, std::uint32_t value) noexcept {
    output[0] = static_cast<std::uint8_t>(value);
    output[1] = static_cast<std::uint8_t>(value >> 8U);
    output[2] = static_cast<std::uint8_t>(value >> 16U);
    output[3] = static_cast<std::uint8_t>(value >> 24U);
}

enum class AckMode {
    VALID,
    NONE,
    WRONG_SOURCE,
    WRONG_COMMAND,
    WRONG_SEQUENCE,
};

class FakeKmboxDevice {
public:
    explicit FakeKmboxDevice(std::vector<AckMode> responses,
                            int keyboard_release_acks_to_drop = 0)
        : responses_(std::move(responses)),
          keyboard_release_acks_to_drop_(keyboard_release_acks_to_drop) {
        socket_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (socket_ == INVALID_SOCKET) return;

        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.S_un.S_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        if (bind(socket_, reinterpret_cast<const sockaddr*>(&address),
                 sizeof(address)) == SOCKET_ERROR) {
            closesocket(socket_);
            socket_ = INVALID_SOCKET;
            return;
        }
        int address_size = sizeof(address);
        if (getsockname(socket_, reinterpret_cast<sockaddr*>(&address),
                        &address_size) == SOCKET_ERROR) {
            closesocket(socket_);
            socket_ = INVALID_SOCKET;
            return;
        }
        port_ = ntohs(address.sin_port);

        const DWORD receive_timeout_ms = 1500;
        setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO,
                   reinterpret_cast<const char*>(&receive_timeout_ms),
                   sizeof(receive_timeout_ms));
        worker_ = std::thread([this] { run(); });
    }

    ~FakeKmboxDevice() {
        finish();
        if (socket_ != INVALID_SOCKET) closesocket(socket_);
    }

    FakeKmboxDevice(const FakeKmboxDevice&) = delete;
    FakeKmboxDevice& operator=(const FakeKmboxDevice&) = delete;

    bool valid() const noexcept {
        return socket_ != INVALID_SOCKET;
    }

    int port() const noexcept {
        return port_;
    }

    void finish() {
        if (worker_.joinable()) worker_.join();
    }

    std::vector<std::vector<std::uint8_t>> packets() const {
        std::lock_guard<std::mutex> lock(packets_mutex_);
        return packets_;
    }

    bool send_monitor(std::uint8_t mouse_buttons,
                      std::initializer_list<std::uint8_t> keys = {}) {
        sockaddr_in destination{};
        {
            std::unique_lock<std::mutex> lock(monitor_mutex_);
            if (!monitor_ready_cv_.wait_for(
                    lock, std::chrono::milliseconds(500),
                    [&] { return monitor_ready_; })) {
                return false;
            }
            destination = monitor_destination_;
        }
        std::array<std::uint8_t, 20U> report{};
        report[1] = mouse_buttons;
        std::copy(keys.begin(), keys.end(), report.begin() + 10U);
        return send_monitor_packet(report, destination);
    }

    bool send_monitor_packet(std::span<const std::uint8_t> report) {
        sockaddr_in destination{};
        {
            std::unique_lock<std::mutex> lock(monitor_mutex_);
            if (!monitor_ready_cv_.wait_for(
                    lock, std::chrono::milliseconds(500),
                    [&] { return monitor_ready_; })) {
                return false;
            }
            destination = monitor_destination_;
        }
        return send_monitor_packet(report, destination);
    }

    bool send_monitor_packet_from_alternate_source(
            std::span<const std::uint8_t> report) {
        sockaddr_in destination{};
        {
            std::unique_lock<std::mutex> lock(monitor_mutex_);
            if (!monitor_ready_cv_.wait_for(
                    lock, std::chrono::milliseconds(500),
                    [&] { return monitor_ready_; })) {
                return false;
            }
            destination = monitor_destination_;
        }
        const SOCKET alternate = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (alternate == INVALID_SOCKET) return false;
        const bool sent = sendto(
            alternate, reinterpret_cast<const char*>(report.data()),
            static_cast<int>(report.size()), 0,
            reinterpret_cast<const sockaddr*>(&destination),
            sizeof(destination)) == static_cast<int>(report.size());
        closesocket(alternate);
        return sent;
    }

private:
    bool send_monitor_packet(std::span<const std::uint8_t> report,
                             const sockaddr_in& destination) {
        return sendto(socket_, reinterpret_cast<const char*>(report.data()),
                      static_cast<int>(report.size()), 0,
                      reinterpret_cast<const sockaddr*>(&destination),
                      sizeof(destination)) == static_cast<int>(report.size());
    }

    void run() noexcept {
        for (const AckMode mode : responses_) {
            std::array<std::uint8_t, 128> buffer{};
            sockaddr_in client{};
            int client_size = sizeof(client);
            const int received = recvfrom(
                socket_, reinterpret_cast<char*>(buffer.data()),
                static_cast<int>(buffer.size()), 0,
                reinterpret_cast<sockaddr*>(&client), &client_size);
            if (received == SOCKET_ERROR) return;
            try {
                std::lock_guard<std::mutex> lock(packets_mutex_);
                packets_.emplace_back(buffer.begin(),
                                      buffer.begin() + received);
            } catch (...) {
                return;
            }
            if (mode == AckMode::NONE ||
                received < static_cast<int>(kHeaderBytes)) {
                continue;
            }
            if (keyboard_release_acks_to_drop_ > 0 && received == 28 &&
                read_u32_le(buffer.data() + 12U) == 0x123c2c2fU &&
                std::all_of(buffer.begin() + kHeaderBytes,
                            buffer.begin() + received,
                            [](auto value) { return value == 0; })) {
                --keyboard_release_acks_to_drop_;
                continue;
            }

            std::array<std::uint8_t, kHeaderBytes> ack{};
            std::copy_n(buffer.begin(), kHeaderBytes, ack.begin());
            if (mode == AckMode::WRONG_COMMAND) {
                write_u32_le(ack.data() + 12,
                             read_u32_le(ack.data() + 12) ^ 1U);
            } else if (mode == AckMode::WRONG_SEQUENCE) {
                write_u32_le(ack.data() + 8,
                             read_u32_le(ack.data() + 8) + 1U);
            }

            SOCKET response_socket = socket_;
            SOCKET wrong_source_socket = INVALID_SOCKET;
            if (mode == AckMode::WRONG_SOURCE) {
                wrong_source_socket = socket(
                    AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                if (wrong_source_socket == INVALID_SOCKET) continue;
                response_socket = wrong_source_socket;
            }
            sendto(response_socket,
                   reinterpret_cast<const char*>(ack.data()),
                   static_cast<int>(ack.size()), 0,
                   reinterpret_cast<const sockaddr*>(&client), client_size);
            if (mode == AckMode::VALID &&
                read_u32_le(buffer.data() + 12U) == kMonitorCommand) {
                std::lock_guard<std::mutex> lock(monitor_mutex_);
                monitor_destination_ = client;
                monitor_destination_.sin_port = htons(static_cast<u_short>(
                    read_u32_le(buffer.data() + 4U) & 0xffffU));
                monitor_ready_ = true;
                monitor_ready_cv_.notify_all();
            }
            if (wrong_source_socket != INVALID_SOCKET) {
                closesocket(wrong_source_socket);
            }
        }
    }

    SOCKET socket_ = INVALID_SOCKET;
    int port_ = 0;
    std::vector<AckMode> responses_;
    int keyboard_release_acks_to_drop_ = 0;
    std::thread worker_;
    mutable std::mutex packets_mutex_;
    std::vector<std::vector<std::uint8_t>> packets_;
    std::mutex monitor_mutex_;
    std::condition_variable monitor_ready_cv_;
    sockaddr_in monitor_destination_{};
    bool monitor_ready_ = false;
};


MouseConfig config_for(int port) {
    MouseConfig config;
    config.backend = MouseBackend::KMBOX_NET;
    config.allow_send_input = true;
    config.kmbox_ip = "127.0.0.1";
    config.kmbox_port = port;
    config.kmbox_uuid = "A1B2C3D4";
    config.kmbox_connect_timeout_ms = 100;
    config.kmbox_command_timeout_ms = 40;
    return config;
}
void test_digit3_keyboard_report_and_unknown_release() {
    std::vector<AckMode> responses(9, AckMode::VALID);
    responses[6] = AckMode::NONE;
    FakeKmboxDevice device(std::move(responses));
    auto mouse = create_test_mouse(config_for(device.port()));
    expect(mouse && !mouse->supports_digit3_key() &&
        mouse->set_digit3_key(true).disposition == KeyboardDisposition::REJECTED,
        "未取得独占时数字 3 不可发送");
    if (!mouse || !mouse->open() || !mouse->supports_digit3_key()) {
        expect(false, "KMBOX 必须支持主键盘 3");
        if (mouse) mouse->close();
        return;
    }
    expect(mouse->set_digit3_key(true).disposition == KeyboardDisposition::ACKNOWLEDGED &&
        mouse->set_wasd_keyboard(1).disposition == KeyboardDisposition::ACKNOWLEDGED &&
        mouse->set_left_shift_key(true).disposition == KeyboardDisposition::ACKNOWLEDGED &&
        mouse->set_digit3_key(false).disposition == KeyboardDisposition::ACKNOWLEDGED,
        "数字 3 与方向键、Shift 复用同一软件键盘报告");
    expect(mouse->set_digit3_key(true).disposition == KeyboardDisposition::APPLICATION_UNKNOWN &&
        !mouse->begin_movement_trace(), "丢失按键回执仍需清理");
    expect(mouse->cleanup_wasd_keyboard().disposition == KeyboardDisposition::ACKNOWLEDGED,
        "未确认的数字 3 按下必须能通过零报告清理");
    mouse->close();
    device.finish();
    const auto packets = device.packets();
    expect(packets.size() == 9, "数字 3 不新增设备命令");
    if (packets.size() != 9) return;
    const auto report = [&](size_t i, unsigned modifiers, unsigned first, unsigned second) {
        const auto& bytes = packets[i];
        return bytes.size() == 28 && read_u32_le(bytes.data() + 12) == 0x123c2c2fU &&
            bytes[16] == modifiers && bytes[17] == 0 && bytes[18] == first && bytes[19] == second &&
            std::all_of(bytes.begin() + 20, bytes.end(), [](auto byte) { return byte == 0; });
    };
    expect(report(2, 0, 0x20, 0) && report(3, 0, 0x1a, 0x20) && report(4, 2, 0x1a, 0x20) &&
        report(5, 2, 0x1a, 0) && report(6, 2, 0x1a, 0x20) && report(7, 0, 0, 0),
        "主键盘数字 3 的 HID usage 必须为 0x20，抬起保留其他软件键，清理释放全部");
}

void test_left_shift_composes_and_traces_without_replacing_other_keys() {
    FakeKmboxDevice device(std::vector<AckMode>(13, AckMode::VALID));
    auto mouse = create_test_mouse(config_for(device.port()));
    expect(mouse && !mouse->supports_left_shift_key() &&
        mouse->set_left_shift_key(true).disposition == KeyboardDisposition::REJECTED,
        "未取得lease不能声明或发送Shift能力");
    expect(mouse && mouse->open() && mouse->supports_left_shift_key(), "KMBOX声明Left Shift能力");
    if (!mouse) return;
    expect(mouse->begin_movement_trace(), "Shift组合录制开始");
    std::array<std::uint8_t, 20> report{};
    report[9] = 0xc3; // 左Ctrl/Shift和范围外右侧修饰键，不能转成软件保活。
    device.send_monitor_packet(report);
    InputSnapshot input;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    do {
        mouse->poll_input(input);
        if (input.state_valid && input.virtual_keys[VK_LSHIFT]) break;
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
    expect(input.state_valid && input.virtual_keys[VK_LSHIFT] && input.virtual_keys[VK_LCONTROL],
        "monitor保留物理Left Shift和Ctrl");
    const auto ack = [&](KeyboardReceipt receipt) {
        expect(receipt.disposition == KeyboardDisposition::ACKNOWLEDGED, "Shift组合键盘事务得到ACK");
    };
    ack(mouse->set_wasd_keyboard(1));
    ack(mouse->set_space_key(true));
    ack(mouse->set_left_shift_key(true));
    ack(mouse->set_left_ctrl_key(true));
    ack(mouse->set_left_shift_key(false));
    ack(mouse->set_left_shift_key(true));
    ack(mouse->set_left_ctrl_key(false));
    ack(mouse->set_space_key(false));
    ack(mouse->set_wasd_keyboard(0));
    ack(mouse->cleanup_wasd_keyboard());
    const auto packets = device.packets();
    expect(packets.size() == 12, "Shift复用单一键盘报告且不安装物理屏蔽");
    if (packets.size() == 12) {
        expect(packets[4][16] == 2 && packets[4][18] == 0x1a && packets[4][19] == 0x2c,
            "Left Shift使用modifier bit1且保留W和Space");
        expect(packets[5][16] == 3 && packets[5][18] == 0x1a && packets[5][19] == 0x2c,
            "Ctrl和Shift合并在同一modifier报告");
        expect(packets[6][16] == 1 && packets[6][18] == 0x1a && packets[6][19] == 0x2c,
            "Shift up只释放Shift并保留Ctrl/W/Space");
        expect(packets[8][16] == 2 && packets[8][18] == 0x1a && packets[8][19] == 0x2c,
            "Ctrl up只释放Ctrl并保留Shift/W/Space");
        expect(packets[9][16] == 2 && packets[9][18] == 0x1a && packets[9][19] == 0 &&
            packets[10][16] == 2 && packets[10][18] == 0,
            "Space及WASD分别释放不得清掉Shift");
        expect(std::all_of(packets[11].begin() + 16, packets[11].end(), [](auto b) { return b == 0; }),
            "cleanup清除Shift及全部软件键且不复制物理修饰键");
    }
    mouse->end_movement_trace();
    MovementTraceBatch trace;
    expect(mouse->read_movement_trace(trace) && !trace.gap && trace.events.size() == 11,
        "Shift物理输入与软件请求全部进入trace");
    if (trace.events.size() == 11) {
        expect(trace.events[0].input.keyboard_modifiers == 3,
            "trace仅扩展记录物理左Shift，不保留范围外修饰键");
        expect(trace.events[3].shift && !trace.events[3].ctrl && trace.events[3].space && trace.events[3].wasd == 1 &&
            trace.events[4].shift && trace.events[4].ctrl && !trace.events[5].shift && trace.events[5].ctrl &&
            trace.events[7].shift && !trace.events[7].ctrl,
            "软件trace记录每次完整Shift/Ctrl/W/Space事实");
        expect(!trace.events[10].shift && !trace.events[10].ctrl && !trace.events[10].space &&
            trace.events[10].wasd == 0 && trace.events[10].acknowledged,
            "trace明确记录Shift清理ACK");
    }
    mouse->poll_input(input);
    expect(input.virtual_keys[VK_LSHIFT] && input.virtual_keys[VK_LCONTROL],
        "软件释放不改写物理Shift/Ctrl快照");
    mouse->close(); device.finish();
}

void test_left_shift_unknown_release_survives_owner_recreation() {
    std::vector<AckMode> responses(11, AckMode::VALID);
    for (std::size_t i = 2; i <= 5; ++i) responses[i] = AckMode::NONE;
    FakeKmboxDevice device(std::move(responses));
    const auto config = config_for(device.port());
    auto mouse = create_test_mouse(config);
    expect(mouse && mouse->open(), "Shift清理债务回环连接");
    if (!mouse) return;
    expect(mouse->set_left_shift_key(true).disposition == KeyboardDisposition::APPLICATION_UNKNOWN,
        "Shift down丢ACK必须为应用未知");
    expect(mouse->set_left_shift_key(false).disposition == KeyboardDisposition::APPLICATION_UNKNOWN &&
        !mouse->begin_movement_trace(), "Shift up丢ACK不能清债或开始新录制");
    expect(mouse->cleanup_wasd_keyboard().disposition == KeyboardDisposition::APPLICATION_UNKNOWN,
        "Shift cleanup丢ACK继续承担释放责任");
    mouse.reset(); // close的零报告仍丢ACK；新owner必须继承同一端点的释放责任。
    mouse = create_test_mouse(config);
    expect(mouse && mouse->open() && mouse->begin_movement_trace(),
        "新owner确认继承的Shift零报告后才可READY和录制");
    if (mouse) {
        mouse->end_movement_trace();
        mouse->close();
    }
    device.finish();
    const auto packets = device.packets();
    expect(packets.size() == 11, "Shift未知释放跨owner仍只使用原键盘清理链");
    if (packets.size() == 11) {
        expect(packets[2][16] == 2, "未知Shift按下确实发送modifier bit1");
        for (std::size_t i : {3U, 4U, 5U, 8U})
            expect(packets[i].size() == 28 &&
                read_u32_le(packets[i].data() + 12) == 0x123c2c2fU &&
                std::all_of(packets[i].begin() + 16, packets[i].end(), [](auto b) { return b == 0; }),
                "释放、cleanup、close和新owner均只发全零报告偿还Shift债务");
        expect(read_u32_le(packets[7].data() + 12) == kConnectCommand &&
            read_u32_le(packets[9].data() + 12) == kMonitorCommand,
            "重建先握手再清Shift债务，确认后才配置监听");
    }
}

void test_left_ctrl_composes_and_preserves_physical_state() {
    FakeKmboxDevice device(std::vector<AckMode>(11, AckMode::VALID));
    auto mouse = create_test_mouse(config_for(device.port()));
    expect(mouse && mouse->open() && mouse->supports_left_ctrl_key(), "KMBOX声明Left Ctrl能力");
    if (!mouse) return;
    std::array<std::uint8_t,20> report{};
    report[9] = 0x01; // 物理Left Ctrl modifier，不能转成软件保活。
    device.send_monitor_packet(report);
    InputSnapshot input;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    do {
        mouse->poll_input(input);
        if (input.state_valid && input.virtual_keys[VK_LCONTROL]) break;
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
    expect(input.state_valid && input.virtual_keys[VK_LCONTROL], "monitor接收物理Ctrl");
    const auto acknowledged = [&](KeyboardReceipt receipt) {
        expect(receipt.disposition == KeyboardDisposition::ACKNOWLEDGED, "Ctrl组合键盘事务得到ACK");
    };
    acknowledged(mouse->set_wasd_keyboard(2));
    acknowledged(mouse->set_space_key(true));
    acknowledged(mouse->set_left_ctrl_key(true));
    acknowledged(mouse->set_wasd_keyboard(8));
    acknowledged(mouse->set_space_key(false));
    acknowledged(mouse->set_left_ctrl_key(false));
    acknowledged(mouse->set_left_ctrl_key(true));
    acknowledged(mouse->cleanup_wasd_keyboard());
    const auto packets = device.packets();
    expect(packets.size() == 10, "Ctrl未安装额外物理mask/unmask");
    if (packets.size() == 10) {
        expect(packets[4][16] == 1 && packets[4][18] == 0x04 && packets[4][19] == 0x2c,
            "Ctrl按下保留A/Space软件键");
        expect(packets[5][16] == 1 && packets[5][18] == 0x07 && packets[5][19] == 0x2c,
            "方向替换保留Ctrl/Space");
        expect(packets[6][16] == 1 && packets[6][18] == 0x07 && packets[6][19] == 0,
            "Space释放不丢Ctrl/D");
        expect(packets[7][16] == 0 && packets[7][18] == 0x07, "Ctrl释放保留D");
        expect(std::all_of(packets[9].begin()+16, packets[9].end(), [](auto byte) { return byte == 0; }),
            "取消清理归零软件Ctrl/WASD/Space且不复制物理Ctrl");
    }
    mouse->poll_input(input);
    expect(input.virtual_keys[VK_LCONTROL], "软件Ctrl释放与cleanup均不改写物理Ctrl快照");
    mouse->close(); device.finish();
}

void test_left_ctrl_unknown_release_keeps_cleanup_debt() {
    FakeKmboxDevice device({AckMode::VALID, AckMode::VALID, AckMode::NONE,
        AckMode::NONE, AckMode::VALID, AckMode::VALID});
    auto mouse = create_test_mouse(config_for(device.port()));
    expect(mouse && mouse->open(), "Ctrl丢ACK回环连接");
    if (!mouse) return;
    expect(mouse->set_left_ctrl_key(true).disposition == KeyboardDisposition::APPLICATION_UNKNOWN,
        "Ctrl down丢ACK为应用未知");
    expect(mouse->set_left_ctrl_key(false).disposition == KeyboardDisposition::APPLICATION_UNKNOWN,
        "Ctrl up丢ACK仍需清理不能假成功");
    expect(mouse->cleanup_wasd_keyboard().disposition == KeyboardDisposition::ACKNOWLEDGED,
        "未知Ctrl释放后cleanup重发零报告直到ACK");
    const auto packets = device.packets();
    expect(packets.size() == 5 && packets[2][16] == 1 && packets[3][16] == 0 && packets[4][16] == 0,
        "Ctrl debt复用已有键盘清理机制");
    mouse->close(); device.finish();
}

void test_packets_and_owned_cleanup() {
    FakeKmboxDevice device(std::vector<AckMode>(10, AckMode::VALID));
    auto mouse = create_test_mouse(config_for(device.port()));
    expect(mouse && mouse->open() && mouse->output_owner_exclusive(), "工厂独占所有者打开本机回环连接");
    expect(mouse->supports_wasd_keyboard(), "KMBOX 支持键盘能力");
    auto competing = create_test_mouse(config_for(device.port()));
    expect(!competing->open(), "第二个所有者不得取得输出权限");
    expect(competing->set_wasd_keyboard(1).disposition == KeyboardDisposition::REJECTED,
           "无所有权时拒绝键盘输出");
    expect(mouse->set_wasd_keyboard(3).disposition == KeyboardDisposition::ACKNOWLEDGED, "WA 整报告收到 ACK");
    expect(mouse->set_wasd_keyboard(10).disposition == KeyboardDisposition::ACKNOWLEDGED, "AD 整报告替换 WA");
    expect(mouse->set_wasd_mask(1, true).disposition == KeyboardDisposition::ACKNOWLEDGED, "屏蔽 W");
    expect(mouse->set_wasd_mask(2, true).disposition == KeyboardDisposition::ACKNOWLEDGED, "屏蔽 A");
    expect(mouse->set_wasd_mask(4, false).disposition == KeyboardDisposition::REJECTED, "不得解除不属于本连接的 S 屏蔽");
    expect(mouse->set_wasd_mask(3, true).disposition == KeyboardDisposition::REJECTED, "屏蔽接口只接受单键");
    expect(mouse->set_wasd_keyboard(16).disposition == KeyboardDisposition::REJECTED, "拒绝非 WASD 位");
    mouse->close();
    device.finish();
    const auto packets = device.packets();
    expect(packets.size() == 10, "握手、监听、两份报告、两次屏蔽、释放、两次解除屏蔽和零报告刷新");
    if (packets.size() != 10) return;
    expect(packets[2].size() == 28 && read_u32_le(packets[2].data()+12) == 0x123c2c2f &&
        packets[2][16] == 0 && packets[2][17] == 0 && packets[2][18] == 0x1a && packets[2][19] == 0x04,
        "官方 12 字节键盘载荷包含 HID W、A");
    expect(packets[3][18] == 0x04 && packets[3][19] == 0x07 && packets[3][20] == 0, "AD 替换后不残留 W");
    expect(packets[4].size() == 16 && read_u32_le(packets[4].data()+12) == 0x23234343 &&
        read_u32_le(packets[4].data()+4) == 0x1a00, "官方逐键屏蔽报头");
    expect(read_u32_le(packets[6].data()+12) == 0x123c2c2f &&
        std::all_of(packets[6].begin()+16, packets[6].end(), [](auto b){return b == 0;}), "关闭时释放软件键报告");
    for (std::size_t i = 7; i < 9; ++i)
        expect(read_u32_le(packets[i].data()+12) == 0x23344343 && read_u32_le(packets[i].data()+4) != 0,
               "关闭只解除本连接的 usage 屏蔽，禁止 unmask_all");
    expect(read_u32_le(packets[9].data()+12) == 0x123c2c2fU &&
        std::all_of(packets[9].begin()+16, packets[9].end(), [](auto value) { return value == 0; }),
        "解除屏蔽后刷新必须是全零软件报告，不合成任何物理持键");
}
void test_all_combinations_and_disabled_output() {
    FakeKmboxDevice device(std::vector<AckMode>(19, AckMode::VALID));
    auto mouse = create_test_mouse(config_for(device.port()));
    expect(mouse->open(), "组合测试连接成功");
    for (std::uint8_t mask = 0; mask < 16; ++mask)
        expect(mouse->set_wasd_keyboard(mask).disposition == KeyboardDisposition::ACKNOWLEDGED,
               "所有 WASD 报告可接受，包括防御性冲突组合");
    mouse->close(); device.finish();
    const auto packets = device.packets();
    const std::vector<std::vector<std::uint8_t>> expected = {
        {},{0x1a},{0x04},{0x1a,0x04},{0x16},{0x1a,0x16},{0x04,0x16},{0x1a,0x04,0x16},
        {0x07},{0x1a,0x07},{0x04,0x07},{0x1a,0x04,0x07},{0x16,0x07},{0x1a,0x16,0x07},
        {0x04,0x16,0x07},{0x1a,0x04,0x16,0x07}};
    expect(packets.size() == 19, "所有组合及最后释放");
    if (packets.size() == 19) for (std::size_t i=0; i<16; ++i) {
        std::vector<std::uint8_t> usages;
        for (std::size_t j=18; j<28; ++j) if(packets[i+2][j]) usages.push_back(packets[i+2][j]);
        expect(usages == expected[i], "HID 报告精确对应组合且无残留 usage");
    }
    FakeKmboxDevice readonly_device({AckMode::VALID,AckMode::VALID,AckMode::VALID});
    auto config = config_for(readonly_device.port()); config.allow_send_input = false;
    mouse = create_test_mouse(config);
    expect(mouse->open(), "只读设备可连接");
    expect(mouse->status() == MouseStatus::DISABLED && mouse->begin_movement_trace(),
        "物理输出禁用时允许被动身法录制");
    readonly_device.send_monitor(0, {0x1a, 0x2c});
    MovementTraceBatch trace_batch;
    const auto trace_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    do {
        mouse->read_movement_trace(trace_batch);
        if (!trace_batch.events.empty()) break;
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < trace_deadline);
    expect(!trace_batch.gap && trace_batch.events.size() == 1 &&
        trace_batch.events.front().kind == MovementTraceEvent::Kind::INPUT &&
        trace_batch.events.front().input.wasd_mask == 1 &&
        trace_batch.events.front().input.keyboard_usages[1] == 0x2c,
        "只读录制收到物理W与跳跃，不需要允许输出");
    mouse->end_movement_trace();
    expect(mouse->set_wasd_keyboard(1).disposition == KeyboardDisposition::REJECTED &&
        mouse->set_wasd_mask(1,true).disposition == KeyboardDisposition::REJECTED &&
        mouse->set_left_shift_key(true).disposition == KeyboardDisposition::REJECTED,
        "输出禁用时不得发送键盘或屏蔽命令");
    mouse->close(); readonly_device.finish();
    const auto readonly_packets = readonly_device.packets();
    expect(readonly_packets.size() == 3 && read_u32_le(readonly_packets.back().data()+12) == kMonitorCommand,
        "未使用键盘能力时关闭只停用监听");
}
void test_ack_loss_cleanup() {
    FakeKmboxDevice device({AckMode::VALID,AckMode::VALID,AckMode::NONE,AckMode::VALID,
        AckMode::WRONG_SEQUENCE,AckMode::VALID,AckMode::VALID});
    auto mouse = create_test_mouse(config_for(device.port()));
    expect(mouse->open(), "超时测试连接成功");
    const auto report = mouse->set_wasd_keyboard(9);
    expect(report.disposition == KeyboardDisposition::APPLICATION_UNKNOWN && report.datagram_sent,
        "已发送但无 ACK 的报告为未知，不是未应用");
    expect(mouse->set_wasd_mask(1,true).disposition == KeyboardDisposition::ACKNOWLEDGED, "部分屏蔽的首键收到 ACK");
    expect(mouse->set_wasd_mask(8,true).disposition == KeyboardDisposition::APPLICATION_UNKNOWN, "部分屏蔽的次键状态未知");
    // 显式清理的报告和 W 成功；D 没有假设备 ACK，保持未知。
    const auto cleanup = mouse->cleanup_wasd_keyboard();
    expect(cleanup.disposition == KeyboardDisposition::APPLICATION_UNKNOWN, "部分清理保留未知结果");
    mouse->close();
    device.finish();
}
void test_reopen_reconciles_unknown_debt() {
    // 首次关闭丢失释放 ACK：屏蔽责任保留。新握手后的释放也丢失 ACK，
    // 因此必须在监听/READY 前拒绝打开；第三次打开完成恢复。
    FakeKmboxDevice device({AckMode::VALID,AckMode::VALID,AckMode::VALID,AckMode::VALID,
        AckMode::NONE,AckMode::VALID,AckMode::VALID,AckMode::NONE,
        AckMode::VALID,AckMode::VALID,AckMode::VALID,AckMode::VALID,AckMode::VALID,AckMode::VALID});
    auto mouse = create_test_mouse(config_for(device.port()));
    expect(mouse->open(), "重开测试连接成功");
    mouse->set_wasd_keyboard(1);
    mouse->set_wasd_mask(1,true);
    mouse->close();
    expect(!mouse->open(), "重连时旧软件键释放未知则拒绝 READY");
    expect(mouse->open(), "后续重连先清理软件键和屏蔽再进入 READY");
    mouse->close(); device.finish();
    const auto packets = device.packets();
    expect(packets.size() == 14, "重连清理和解除屏蔽后刷新的数据包数量符合预期");
    if (packets.size() == 14) {
        expect(read_u32_le(packets[5].data()+12) == kMonitorCommand,
            "软件键释放失败不得解除物理 W 屏蔽");
        expect(read_u32_le(packets[8].data()+12) == kConnectCommand &&
            read_u32_le(packets[9].data()+12) == 0x123c2c2f &&
            read_u32_le(packets[10].data()+12) == 0x23344343 &&
            read_u32_le(packets[11].data()+12) == 0x123c2c2f &&
            std::all_of(packets[11].begin()+16, packets[11].end(), [](auto value) { return value == 0; }) &&
            read_u32_le(packets[12].data()+12) == kMonitorCommand,
            "新连接先释放、解除本连接屏蔽并零报告刷新，最后启动监听");
    }
}
void test_cleanup_refreshes_only_empty_software_report() {
    for (const bool still_held : {true, false}) {
        FakeKmboxDevice device(std::vector<AckMode>(8, AckMode::VALID));
        auto mouse = create_test_mouse(config_for(device.port()));
        expect(mouse && mouse->open(), "物理持键归还协议测试连接成功");
        if (!mouse) continue;
        device.send_monitor(0, {0x1a, 0x14}); // 物理W和非WASD的Q
        InputSnapshot input;
        const auto wait_input = [&](bool held) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            do {
                mouse->poll_input(input);
                if (input.state_valid && input.virtual_keys['W'] == held && input.virtual_keys['Q']) return true;
                std::this_thread::yield();
            } while (std::chrono::steady_clock::now() < deadline);
            return false;
        };
        expect(wait_input(true), "先接收真实输入快照中的W与Q");
        expect(mouse->set_wasd_mask(1, true).disposition == KeyboardDisposition::ACKNOWLEDGED &&
            mouse->set_wasd_keyboard(4).disposition == KeyboardDisposition::ACKNOWLEDGED, "只屏蔽物理W并软件反向S");
        if (!still_held) { device.send_monitor(0, {0x14}); expect(wait_input(false), "取消前物理W已释放"); }
        expect(mouse->cleanup_wasd_keyboard().disposition == KeyboardDisposition::ACKNOWLEDGED, "清理候选所有步骤收到ACK");
        const auto packets = device.packets();
        expect(packets.size() == 7, "cleanup必须包含软件0、逐键unmask、最后软件0刷新三个步骤");
        if (packets.size() == 7) {
            const auto empty_report = [&](std::size_t index) {
                return packets[index].size() == 28 && read_u32_le(packets[index].data()+12) == 0x123c2c2fU &&
                    std::all_of(packets[index].begin()+16, packets[index].end(), [](auto value) { return value == 0; });
            };
            expect(empty_report(4) && read_u32_le(packets[5].data()+12) == 0x23344343U &&
                read_u32_le(packets[5].data()+4) == 0x1a00U && empty_report(6),
                "只解除本owner的W，最后刷新不复制W或Q为软件DOWN");
        }
        mouse->poll_input(input);
        expect(input.virtual_keys['W'] == still_held && input.virtual_keys['Q'],
            "清理不改写物理快照，不恢复已经释放的W或干涉Q");
        mouse->close(); device.finish();
    }
}

void test_movement_wad_release_uses_current_physical_state() {
    for (int ending : {0,1,2}) {
        FakeKmboxDevice device(std::vector<AckMode>(12, AckMode::VALID));
        auto mouse=create_test_mouse(config_for(device.port()));
        expect(mouse && mouse->open(), "身法WAD接管假设备连接");
        if(!mouse)continue;
        InputSnapshot input;
        const auto wait_keys=[&](bool w,bool a,bool d) {
            const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(1);
            do {mouse->poll_input(input);if(input.state_valid && input.virtual_keys['W']==w &&
                input.virtual_keys['A']==a && input.virtual_keys['D']==d && input.virtual_keys['Q'])return true;
                std::this_thread::yield();}while(std::chrono::steady_clock::now()<deadline);
            return false;
        };
        device.send_monitor(0,{0x1a,0x04,0x14});expect(wait_keys(true,true,false),"接收初始物理W/A");
        for(std::uint8_t key:{1,2,8})expect(mouse->set_wasd_mask(key,true).disposition==KeyboardDisposition::ACKNOWLEDGED,"逐键屏蔽W/A/D");
        expect(mouse->set_wasd_keyboard(8).disposition==KeyboardDisposition::ACKNOWLEDGED,"程序发D");
        if(ending==1)device.send_monitor(0,{0x14});
        if(ending==2)device.send_monitor(0,{0x07,0x14});
        expect(wait_keys(ending==0,ending==0,ending==2),"屏蔽后monitor仍反映松键或新按D");
        expect(mouse->cleanup_wasd_keyboard().disposition==KeyboardDisposition::ACKNOWLEDGED,"清理WAD已确认");
        const auto packets=device.packets();
        expect(packets.size()==11,"WAD清理命令数量");
        if(packets.size()==11) {
            const auto empty=[&](std::size_t i){return packets[i].size()==28 && read_u32_le(packets[i].data()+12)==0x123c2c2fU &&
                std::all_of(packets[i].begin()+16,packets[i].end(),[](auto byte){return byte==0;});};
            expect(empty(6) && empty(10),"释放和恢复刷新只发零软件键态，不补按初始快照");
            const std::array<std::uint32_t,3> usages{0x1a00U,0x0400U,0x0700U};
            for(std::size_t i=0;i<3;++i)expect(read_u32_le(packets[7+i].data()+12)==0x23344343U && read_u32_le(packets[7+i].data()+4)==usages[i],"只恢复本owner的WAD屏蔽");
        }
        expect(wait_keys(ending==0,ending==0,ending==2),"结束保持最新物理状态而非开始状态");
        mouse->close();device.finish();
    }
}

void test_last_refresh_debt_survives_retry_and_recreation() {
    for (const bool recreate : {false, true}) {
        std::vector<AckMode> responses(recreate ? 13 : 9, AckMode::VALID);
        responses[6] = AckMode::NONE; // 最后刷新已发送但未确认
        if (recreate) responses[7] = AckMode::NONE; // 销毁时重试仍未确认
        FakeKmboxDevice device(std::move(responses));
        auto config = config_for(device.port());
        auto mouse = create_test_mouse(config);
        expect(mouse && mouse->open(), "刷新债务测试连接成功");
        if (!mouse) continue;
        expect(mouse->set_wasd_mask(1, true).disposition == KeyboardDisposition::ACKNOWLEDGED &&
            mouse->set_wasd_keyboard(4).disposition == KeyboardDisposition::ACKNOWLEDGED, "建立W屏蔽与反向S报告");
        expect(mouse->cleanup_wasd_keyboard().disposition == KeyboardDisposition::APPLICATION_UNKNOWN,
            "unmask已ACK但最后零报告未ACK仍是清理未知");
        if (recreate) {
            mouse.reset();
            mouse = create_test_mouse(config);
            expect(mouse && mouse->open(), "新owner必须先完成继承的零报告刷新才进入READY");
        } else {
            expect(mouse->cleanup_wasd_keyboard().disposition == KeyboardDisposition::ACKNOWLEDGED,
                "相同owner下一次cleanup应再次发送未确认刷新");
            const auto count = device.packets().size();
            expect(mouse->cleanup_wasd_keyboard().disposition == KeyboardDisposition::ACKNOWLEDGED &&
                device.packets().size() == count, "刷新ACK之后清债，空cleanup不再发送");
        }
        mouse->close(); device.finish();
        const auto packets = device.packets();
        expect(packets.size() == (recreate ? 13U : 9U), "刷新责任重试的数据包数量准确");
        const auto empty_report = [&](std::size_t index) {
            return index < packets.size() && packets[index].size() == 28 &&
                read_u32_le(packets[index].data()+12) == 0x123c2c2fU &&
                std::all_of(packets[index].begin()+16, packets[index].end(), [](auto value) { return value == 0; });
        };
        expect(empty_report(6) && empty_report(7), "失败与重试均只发送全零软件报告");
        if (recreate) expect(empty_report(10), "跨owner恢复只刷新零报告，不重复已ACK的W解除屏蔽");
    }
}
void test_factory_recreation_reconciles_endpoint_keyboard_debt() {
    // 只丢软件键释放的 ACK，握手和监听仍正常；遗忘债务的旧实现会错误进入 READY。
    std::vector<AckMode> responses(22, AckMode::VALID);
    responses[12] = AckMode::NONE;
    FakeKmboxDevice device(std::move(responses), 2);
    auto config = config_for(device.port());
    auto mouse = create_test_mouse(config);
    expect(mouse && mouse->open(), "跨 factory 恢复测试连接成功");
    if (!mouse) return;
    expect(mouse->set_wasd_keyboard(9).disposition == KeyboardDisposition::ACKNOWLEDGED &&
        mouse->set_wasd_mask(1, true).disposition == KeyboardDisposition::ACKNOWLEDGED &&
        mouse->set_wasd_mask(8, true).disposition == KeyboardDisposition::ACKNOWLEDGED,
        "旧 owner 持有软件 WD 与 W、D 屏蔽");
    mouse.reset();

    // 超时和 UUID 大小写改变仍是同一协议端点，必须继承已销毁 owner 的责任。
    config.kmbox_command_timeout_ms = 60;
    config.kmbox_uuid = "a1b2c3d4";
    mouse = create_test_mouse(config);
    expect(mouse && !mouse->open() && !mouse->output_owner_exclusive(),
        "旧 owner 已销毁，释放仍未知的新 owner 必须拒绝 READY 并释放 lease");
    mouse.reset();

    mouse = create_test_mouse(config);
    expect(mouse && !mouse->open(), "软件键释放已确认但 D 解除屏蔽未知仍拒绝 READY");
    mouse.reset();

    mouse = create_test_mouse(config);
    expect(mouse && mouse->open() && mouse->output_owner_exclusive(),
        "下个 factory owner 确认剩余 D 清理后才能进入 READY");
    mouse.reset();
    mouse = create_test_mouse(config);
    expect(mouse && mouse->open(), "清理完成后再次重建没有残留债务");
    mouse.reset();
    device.finish();

    const auto packets = device.packets();
    expect(packets.size() == 22, "跨 factory 清理和恢复包含未确认刷新责任的数据包数量");
    if (packets.size() != 22) return;
    const auto command = [&](std::size_t index) {
        return read_u32_le(packets[index].data() + 12U);
    };
    const auto is_release = [&](std::size_t index) {
        return packets[index].size() == 28 && command(index) == 0x123c2c2fU &&
            std::all_of(packets[index].begin() + kHeaderBytes, packets[index].end(),
                        [](auto value) { return value == 0; });
    };
    expect(is_release(5) && command(6) == kMonitorCommand &&
        command(7) == kConnectCommand && is_release(8),
        "关闭和首次重建只尝试释放软件键，未确认前不解除屏蔽或启动新监听");
    expect(command(9) == kConnectCommand && is_release(10) &&
        command(11) == 0x23344343U && read_u32_le(packets[11].data() + 4U) == 0x1a00U &&
        command(12) == 0x23344343U && read_u32_le(packets[12].data() + 4U) == 0x0700U,
        "软件键明确释放后只解除继承的 W、D，禁止 unmask_all 或触碰 A、S");
    expect(command(13) == kConnectCommand && is_release(14) && command(15) == 0x23344343U &&
        read_u32_le(packets[15].data() + 4U) == 0x0700U && is_release(16) && command(17) == kMonitorCommand,
        "部分清理跨销毁保留未确认D与零报告刷新责任，不再次解除已确认W");
    expect(command(19) == kConnectCommand && command(20) == kMonitorCommand,
        "全部清理 ACK 后删除端点债务，再次重建直接握手和监听");
}
void test_movement_trace_includes_physical_and_internal_cleanup() {
    FakeKmboxDevice device(std::vector<AckMode>(14, AckMode::VALID));
    auto mouse = create_test_mouse(config_for(device.port()));
    expect(mouse && mouse->open(), "trace回环设备连接");
    if (!mouse) return;
    device.send_monitor(1, {0x1a, 0x14});
    InputSnapshot input;
    const auto wait_sequence = [&](std::uint64_t previous) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        do {
            mouse->poll_input(input);
            if (input.state_valid && input.sequence > previous) return true;
            std::this_thread::yield();
        } while (std::chrono::steady_clock::now() < deadline);
        return false;
    };
    expect(wait_sequence(0), "trace开始前收到物理W");
    expect(mouse->set_input_report_subscription(true) && mouse->begin_movement_trace(),
           "独立trace可与原始报告订阅共存");
    expect(!mouse->begin_movement_trace(), "重复begin拒绝");
    std::array<std::uint8_t, 20> report{};
    report[1] = 1; report[2] = 7; report[4] = 0xfe; report[5] = 0xff;
    report[6] = 1; report[9] = 3; report[10] = 0x1a; report[11] = 0x14;
    const auto before = input.sequence;
    device.send_monitor_packet(report);
    expect(wait_sequence(before), "trace采集原始XY滚轮");
    const auto ack = [&](KeyboardReceipt receipt) {
        expect(receipt.disposition == KeyboardDisposition::ACKNOWLEDGED, "trace键盘事务ACK");
    };
    ack(mouse->set_wasd_mask(1, true)); ack(mouse->set_wasd_mask(2, true));
    ack(mouse->set_wasd_keyboard(8)); ack(mouse->set_space_key(true));
    ack(mouse->set_left_ctrl_key(true));
    expect(mouse->move({12, -3}).succeeded, "trace软件XY收到ACK");
    expect(mouse->scroll_wheel(-2).succeeded, "独立滚轮命令收到ACK");
    ack(mouse->cleanup_wasd_keyboard());
    mouse->end_movement_trace();
    MovementTraceBatch batch;
    expect(mouse->read_movement_trace(batch) && !batch.gap && batch.events.size() == 13,
           "基线、物理报告、全部内部清理命令均可消费");
    if (batch.events.size() == 13) {
        const auto& base = batch.events[0]; const auto& physical = batch.events[1];
        expect(base.baseline && base.input.wasd_mask == 1 && base.at_ns >= base.input.received_at_steady_ns,
               "已按住W在录制开始形成基线");
        expect(!physical.baseline && physical.input.raw_x == 7 && physical.input.raw_y == -2 &&
               physical.input.raw_wheel == 1 && physical.input.keyboard_modifiers == 3 &&
               physical.input.mouse_buttons == 0 && physical.input.keyboard_usages[1] == 0,
               "保留指定身法范围，不录Q和鼠标按钮");
        expect(batch.events[6].space && batch.events[6].ctrl && batch.events[6].wasd == 8,
               "软件组合键报告完整");
        expect(batch.events[7].dx == 12 && batch.events[7].dy == -3 &&
               batch.events[8].kind == MovementTraceEvent::Kind::WHEEL && batch.events[8].wheel == -2,
               "软件位移和滚轮分别记录");
        expect(batch.events[9].kind == MovementTraceEvent::Kind::KEYBOARD &&
               batch.events[9].wasd == 0 && !batch.events[9].space && !batch.events[9].ctrl &&
               !batch.events[10].masked && batch.events[10].wasd == 1 &&
               !batch.events[11].masked && batch.events[11].wasd == 2 &&
               batch.events[12].kind == MovementTraceEvent::Kind::KEYBOARD,
               "清理的零软件报告、逐键unmask、最后刷新全部录入");
        for (std::size_t i = 2; i < batch.events.size(); ++i)
            expect(batch.events[i].acknowledged && batch.events[i].completed_ns >= batch.events[i].at_ns,
                   "软件事件保留请求与ACK时刻");
    }
    InputReportCursor cursor; InputReportBatch original;
    expect(mouse->read_input_reports(cursor, original) && original.count == 1 &&
           original.events[0].mouse_buttons == 1 && original.events[0].keyboard_usages[1] == 0x14,
           "trace不抢占、不删改既有原始报告订阅");
    const auto packets = device.packets();
    expect(packets.size() == 13 && packets[8].size() == 72 &&
           read_u32_le(packets[8].data() + 12) == 0xffeead38U &&
           read_u32_le(packets[8].data() + 20) == 0 && read_u32_le(packets[8].data() + 24) == 0 &&
           read_u32_le(packets[8].data() + 28) == static_cast<std::uint32_t>(-2),
           "wheel独立命令、长度、零XY与有符号载荷符合协议");
    expect(mouse->begin_movement_trace(), "正常结束且责任清零后可重录");
    mouse->close();
    expect(mouse->read_movement_trace(batch) && batch.gap, "close尾数据可读并明确录制中断");
    device.finish();
}

void test_movement_trace_stop_waits_for_unknown_receipt() {
    FakeKmboxDevice device({AckMode::VALID, AckMode::VALID, AckMode::NONE,
                           AckMode::VALID, AckMode::VALID});
    auto mouse = create_test_mouse(config_for(device.port()));
    expect(mouse && mouse->open() && mouse->begin_movement_trace(), "未知ACK录制开始");
    if (!mouse) return;
    KeyboardReceipt receipt;
    std::thread sender([&] { receipt = mouse->set_wasd_keyboard(1); });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (device.packets().size() < 3 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    mouse->end_movement_trace();
    sender.join();
    MovementTraceBatch batch;
    expect(receipt.disposition == KeyboardDisposition::APPLICATION_UNKNOWN &&
           mouse->read_movement_trace(batch) && batch.events.size() == 1 &&
           !batch.events[0].acknowledged && batch.events[0].wasd == 1 &&
           batch.events[0].completed_ns >= batch.events[0].at_ns,
           "stop等待已发命令结束，丢ACK不得漏记或假装已确认");
    expect(!mouse->begin_movement_trace(), "未清软件责任不能新录制");
    expect(mouse->cleanup_wasd_keyboard().disposition == KeyboardDisposition::ACKNOWLEDGED,
           "未知软件键已清理");
    mouse->close(); device.finish();
}

void test_event_journal() {
    FakeKmboxDevice device({AckMode::VALID,AckMode::VALID});
    auto mouse = create_test_mouse(config_for(device.port()));
    expect(mouse->open(), "事件测试连接成功");
    WasdEventCursor first, second;
    WasdEventBatch batch;
    expect(mouse->read_wasd_events(first,batch) && !batch.subscribed && batch.count == 0, "事件记录默认关闭");
    expect(mouse->set_wasd_event_subscription(true), "显式启用订阅");
    device.send_monitor(0,{0x1a});
    device.send_monitor(0,{0x1a,0x04});
    device.send_monitor(0,{});
    device.send_monitor(0,{0x1a,0x16});
    device.send_monitor(0,{1});
    const auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(1);
    std::vector<WasdEvent> events;
    while (events.size() < 5 && std::chrono::steady_clock::now()<deadline) {
        mouse->read_wasd_events(first,batch);
        events.insert(events.end(),batch.events.begin(),batch.events.begin()+batch.count);
        std::this_thread::yield();
    }
    expect(events.size() == 5, "消费者读取前保留快速边沿");
    if (events.size() == 5) {
        expect(events[0].held_mask == 1 && events[1].held_mask == 3 && events[2].held_mask == 0 &&
            events[3].held_mask == 5 && events[3].state_valid, "W、WA、释放与 WS 冲突保留事实掩码");
        expect(!events[4].state_valid && events[4].held_mask == 5, "HID 滚动错误无效且不伪造释放");
        expect(events[0].received_at_steady_ns > 0 && events[4].sequence > events[0].sequence, "事件包含时间和序号");
    }
    mouse->read_wasd_events(second,batch);
    expect(batch.count == 5, "独立游标读取不破坏事件");
    InputSnapshot snapshot;
    mouse->poll_input(snapshot);
    expect(!snapshot.state_valid && snapshot.virtual_keys['W'], "滚动错误保留键态但快照无效");
    // 等待快照序号推进后再发送，避免回环 UDP 丢包被误认为环形缓冲溢出。
    for (int i=0; i<270; ++i) {
        mouse->poll_input(snapshot); const auto prior = snapshot.sequence;
        device.send_monitor(0, {(i%2) ? std::uint8_t(0x04) : std::uint8_t(0x1a)});
        const auto until = std::chrono::steady_clock::now()+std::chrono::seconds(1);
        do { mouse->poll_input(snapshot); std::this_thread::yield(); }
        while (snapshot.sequence == prior && std::chrono::steady_clock::now()<until);
    }
    mouse->read_wasd_events(first,batch);
    expect(batch.gap && batch.count == 64, "有界溢出显式报告");
    const auto old_epoch = first.epoch;
    mouse->set_wasd_event_subscription(false);
    mouse->set_wasd_event_subscription(true);
    mouse->read_wasd_events(first,batch);
    expect(batch.gap && batch.count == 0 && first.epoch != old_epoch, "订阅代际重置事实");
    mouse->close();
}
} // namespace
int main() {
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2,2), &data) != 0) return 2;
    test_digit3_keyboard_report_and_unknown_release();
    test_left_shift_composes_and_traces_without_replacing_other_keys();
    test_left_shift_unknown_release_survives_owner_recreation();
    test_left_ctrl_composes_and_preserves_physical_state();
    test_left_ctrl_unknown_release_keeps_cleanup_debt();
    test_packets_and_owned_cleanup();
    test_cleanup_refreshes_only_empty_software_report();
    test_movement_wad_release_uses_current_physical_state();
    test_last_refresh_debt_survives_retry_and_recreation();
    test_all_combinations_and_disabled_output();
    test_ack_loss_cleanup();
    test_reopen_reconciles_unknown_debt();
    test_factory_recreation_reconciles_endpoint_keyboard_debt();
    test_event_journal();
    test_movement_trace_includes_physical_and_internal_cleanup();
    test_movement_trace_stop_waits_for_unknown_receipt();
    test_win32_input_stays_unverified_without_owned_source();
    WSACleanup();
    std::cout << "KMBOX 键盘测试失败数=" << failures << '\n';
    return failures ? 1 : 0;
}
