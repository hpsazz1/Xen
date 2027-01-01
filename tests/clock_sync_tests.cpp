#define NOMINMAX
#define WIN32_LEAN_AND_MEAN

#include <WinSock2.h>
#include <WS2tcpip.h>

#include "clock_sync/clock_sync.h"
#include "clock_sync/clock_sync_internal.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <string>
#include <thread>

namespace {

int failures = 0;

void expect(bool condition, const std::string& message) {
    if (condition) return;
    ++failures;
    std::cerr << "[失败] " << message << '\n';
}

unsigned short reserve_loopback_port() noexcept {
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return 0;
    const SOCKET socket_handle = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (socket_handle == INVALID_SOCKET) {
        WSACleanup();
        return 0;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    unsigned short port = 0;
    if (bind(socket_handle, reinterpret_cast<sockaddr*>(&address),
             sizeof(address)) != SOCKET_ERROR) {
        int size = sizeof(address);
        if (getsockname(socket_handle, reinterpret_cast<sockaddr*>(&address),
                        &size) != SOCKET_ERROR) {
            port = ntohs(address.sin_port);
        }
    }
    closesocket(socket_handle);
    WSACleanup();
    return port;
}

void test_protocol_round_trip() {
    clock_sync::detail::Request request;
    request.request_id = 42;
    request.requester_send_steady_ns = 8'000'000'000ULL;
    std::array<std::uint8_t, clock_sync::detail::kRequestBytes> request_packet{};
    clock_sync::detail::Request parsed_request;
    expect(clock_sync::detail::serialize_request(request, request_packet) &&
               clock_sync::detail::parse_request(
                   request_packet, parsed_request) &&
               parsed_request.request_id == request.request_id &&
               parsed_request.requester_send_steady_ns ==
                   request.requester_send_steady_ns,
           "时钟请求必须固定长度并完整往返 request id 与本地发送时刻");

    clock_sync::detail::Response response;
    response.request_id = request.request_id;
    response.requester_send_steady_ns = request.requester_send_steady_ns;
    response.source_session_id = 99;
    response.source_receive_utc_ns = 1'700'000'000'001'000'000ULL;
    response.source_send_utc_ns = 1'700'000'000'001'100'000ULL;
    std::array<std::uint8_t, clock_sync::detail::kResponseBytes> response_packet{};
    clock_sync::detail::Response parsed_response;
    expect(clock_sync::detail::serialize_response(response, response_packet) &&
               clock_sync::detail::parse_response(
                   response_packet, parsed_response) &&
               parsed_response.source_session_id ==
                   response.source_session_id &&
               parsed_response.source_receive_utc_ns ==
                   response.source_receive_utc_ns &&
               parsed_response.source_send_utc_ns ==
                   response.source_send_utc_ns,
           "时钟响应必须保留源会话、UTC receive 与 UTC send");

    response_packet[0] = 'B';
    expect(!clock_sync::detail::parse_response(
               response_packet, parsed_response),
           "时钟协议必须拒绝 magic 损坏的响应");
}

void test_affine_mapping_and_expiry() {
    constexpr double kClockRate = 1.00002;
    constexpr double kClockOffsetNs = -1.69e18;
    constexpr std::uint64_t kSourceOrigin =
        1'700'000'000'000'000'000ULL;
    constexpr std::uint64_t kForwardDelayNs = 1'000'000ULL;
    constexpr std::uint64_t kReverseDelayNs = 3'000'000ULL;
    constexpr std::uint64_t kProcessingNs = 100'000ULL;
    const auto local_from_source = [=](std::uint64_t source_ns) {
        return static_cast<std::uint64_t>(std::llround(
            kClockRate * static_cast<double>(source_ns) + kClockOffsetNs));
    };

    clock_sync::detail::AffineMapper mapper;
    std::uint64_t last_local_receive = 0;
    for (std::uint64_t index = 0; index < 5; ++index) {
        const std::uint64_t source_at_request =
            kSourceOrigin + index * 250'000'000ULL;
        clock_sync::detail::Sample sample;
        sample.source_session_id = 7;
        sample.requester_send_steady_ns =
            local_from_source(source_at_request);
        sample.source_receive_utc_ns =
            source_at_request + kForwardDelayNs;
        sample.source_send_utc_ns =
            sample.source_receive_utc_ns + kProcessingNs;
        sample.requester_receive_steady_ns = local_from_source(
            sample.source_send_utc_ns + kReverseDelayNs);
        last_local_receive = sample.requester_receive_steady_ns;
        expect(mapper.add_sample(sample),
               "同一 source session 的合法四时间戳样本必须进入映射窗口");
    }

    const std::uint64_t source_frame_ns =
        kSourceOrigin + 700'000'000ULL;
    const auto local_now = std::chrono::steady_clock::time_point(
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::nanoseconds(last_local_receive + 10'000'000ULL)));
    const auto mapped = mapper.map_utc_ns(
        source_frame_ns, local_now, std::chrono::seconds(1));
    const auto expected_local = std::chrono::steady_clock::time_point(
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::nanoseconds(local_from_source(source_frame_ns))));
    const double mapping_error_ms = std::abs(
        std::chrono::duration<double, std::milli>(
            mapped.local_time - expected_local).count());
    expect(mapped.valid && mapped.status == clock_sync::MappingStatus::VALID &&
               mapped.sample_count == 5 &&
               std::abs(mapped.clock_rate - kClockRate) < 1e-6 &&
               mapped.round_trip_ms > 3.9 &&
               mapping_error_ms <= mapped.uncertainty_ms,
           "重复双向交换必须拟合 affine rate，并用 RTT 覆盖路径非对称误差");

    const auto stale = mapper.map_utc_ns(
        source_frame_ns, local_now + std::chrono::seconds(2),
        std::chrono::seconds(1));
    expect(!stale.valid && stale.status == clock_sync::MappingStatus::STALE,
           "映射超过显式最大年龄后必须变为 STALE，不能沿用旧 offset");

    clock_sync::detail::Sample restarted;
    restarted.source_session_id = 8;
    restarted.requester_send_steady_ns = last_local_receive + 20'000'000ULL;
    restarted.source_receive_utc_ns = source_frame_ns + 20'000'000ULL;
    restarted.source_send_utc_ns =
        restarted.source_receive_utc_ns + 50'000ULL;
    restarted.requester_receive_steady_ns =
        restarted.requester_send_steady_ns + 2'000'000ULL;
    expect(mapper.add_sample(restarted),
           "source process 重启后的首个合法样本必须开启新 session");
    const auto warming = mapper.map_utc_ns(
        restarted.source_send_utc_ns,
        std::chrono::steady_clock::time_point(
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::nanoseconds(
                    restarted.requester_receive_steady_ns + 1'000'000ULL))),
        std::chrono::seconds(1));
    expect(!warming.valid &&
               warming.status == clock_sync::MappingStatus::WARMING &&
               warming.sample_count == 1 &&
               warming.source_session_id == restarted.source_session_id,
           "source session 改变必须清空旧映射并重新 WARMING");

    // 单次 source_processing > local_round_trip 离群样本只能拒绝本样本，不能重置健康窗口。
    clock_sync::detail::AffineMapper outlier_mapper;
    std::uint64_t healthy_receive = 0;
    for (std::uint64_t index = 0; index < 4; ++index) {
        const std::uint64_t source_at_request =
            kSourceOrigin + index * 250'000'000ULL;
        clock_sync::detail::Sample sample;
        sample.source_session_id = 11;
        sample.requester_send_steady_ns =
            local_from_source(source_at_request);
        sample.source_receive_utc_ns =
            source_at_request + kForwardDelayNs;
        sample.source_send_utc_ns =
            sample.source_receive_utc_ns + kProcessingNs;
        sample.requester_receive_steady_ns = local_from_source(
            sample.source_send_utc_ns + kReverseDelayNs);
        healthy_receive = sample.requester_receive_steady_ns;
        expect(outlier_mapper.add_sample(sample),
               "离群回归前健康样本必须进入窗口");
    }
    clock_sync::detail::Sample jitter_outlier;
    jitter_outlier.source_session_id = 11;
    jitter_outlier.requester_send_steady_ns = healthy_receive + 10'000'000ULL;
    jitter_outlier.requester_receive_steady_ns =
        jitter_outlier.requester_send_steady_ns + 2'000'000ULL;
    jitter_outlier.source_receive_utc_ns =
        kSourceOrigin + 1'000'000'000ULL;
    jitter_outlier.source_send_utc_ns =
        jitter_outlier.source_receive_utc_ns + 5'000'000ULL;
    expect(!outlier_mapper.add_sample(jitter_outlier),
           "source_processing > local_round_trip 的单次抖动样本必须拒绝");
    const auto after_outlier = outlier_mapper.map_utc_ns(
        kSourceOrigin + 900'000'000ULL,
        std::chrono::steady_clock::time_point(
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                std::chrono::nanoseconds(healthy_receive + 15'000'000ULL))),
        std::chrono::seconds(1));
    expect(after_outlier.valid &&
               after_outlier.status == clock_sync::MappingStatus::VALID &&
               after_outlier.sample_count == 4 &&
               after_outlier.source_session_id == 11,
           "单样本离群拒绝后必须保留原健康拟合窗口与 VALID 状态，不得触发重置");
}

void test_mapping_signed_nanosecond_boundary() {
    // 二进制精确样本避免拟合舍入掩盖转换边界；不修改系统时钟。
    constexpr std::uint64_t kLimit = std::uint64_t{1} << 63;
    constexpr std::uint64_t kSourceOrigin = std::uint64_t{1} << 60;
    constexpr std::uint64_t kOffset = std::uint64_t{1} << 30;
    constexpr std::uint64_t kLocalOrigin = kLimit - kOffset;
    clock_sync::detail::AffineMapper mapper;
    std::uint64_t last_receive = 0;
    for (std::uint64_t i = 0; i < 3; ++i) {
        const auto delta = i * (std::uint64_t{1} << 26);
        clock_sync::detail::Sample sample;
        sample.source_session_id = 17;
        sample.requester_send_steady_ns = kLocalOrigin + delta;
        sample.source_receive_utc_ns = kSourceOrigin + delta + (std::uint64_t{1} << 20);
        sample.source_send_utc_ns = sample.source_receive_utc_ns + (std::uint64_t{1} << 12);
        sample.requester_receive_steady_ns = sample.requester_send_steady_ns +
            (std::uint64_t{1} << 21) + (std::uint64_t{1} << 12);
        last_receive = sample.requester_receive_steady_ns;
        expect(mapper.add_sample(sample), "上界测试三点样本必须合法且可接受");
    }
    const auto now = std::chrono::steady_clock::time_point(
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::nanoseconds(static_cast<std::int64_t>(last_receive))));
    const auto query = [&](std::uint64_t source) {
        return mapper.map_utc_ns(source, now, std::chrono::seconds(1));
    };
    const auto inside = query(kSourceOrigin + kOffset - 1024);
    expect(inside.valid && inside.status == clock_sync::MappingStatus::VALID &&
               inside.clock_rate == 1.0 &&
               std::chrono::duration_cast<std::chrono::nanoseconds>(
                   inside.local_time.time_since_epoch()).count() ==
                   static_cast<std::int64_t>(kLimit - 1024),
           "2^63以下最近可表示double仍须精确映射，不能扩大拒绝合法范围");
    for (const auto source : {kSourceOrigin + kOffset, kSourceOrigin + kOffset + 4096}) {
        const auto outside = query(source);
        std::cout << "signed-range source=" << source << " valid=" << outside.valid
                  << " mapped_ns=" << std::chrono::duration_cast<std::chrono::nanoseconds>(
                         outside.local_time.time_since_epoch()).count() << '\n';
        expect(!outside.valid && outside.status == clock_sync::MappingStatus::INVALID,
               "映射至2^63及以上必须在llround前拒绝，不得将负时间标为VALID");
    }
    expect(query(kSourceOrigin + kOffset - 1024).valid,
           "非法查询不得破坏已有健康拟合窗口");
}

void test_client_server_loopback() {
    const unsigned short port = reserve_loopback_port();
    expect(port != 0, "时钟回环测试必须取得临时 UDP 端口");
    if (port == 0) return;

    clock_sync::Server server;
    clock_sync::ServerConfig server_config;
    server_config.bind_url =
        "udp://127.0.0.1:" + std::to_string(port);
    expect(server.open(server_config),
           "生产源机时钟服务必须能监听回环端口: " +
               server.last_error());
    std::atomic<bool> stop{false};
    std::atomic<bool> server_ok{true};
    std::thread server_thread([&] {
        while (!stop.load(std::memory_order_acquire)) {
            if (!server.serve_once(50)) {
                server_ok.store(false, std::memory_order_release);
                break;
            }
        }
    });

    clock_sync::Client client;
    clock_sync::ClientConfig client_config;
    client_config.source_url = server_config.bind_url;
    client_config.exchange_interval_ms = 50;
    client_config.response_timeout_ms = 100;
    client_config.maximum_mapping_age_ms = 500;
    expect(client.open(client_config),
           "生产 NDI 时钟客户端必须能连接回环端点: " +
               client.last_error());

    clock_sync::MappingResult mapped;
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < deadline) {
        const auto source_100ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count() /
            100;
        mapped = client.map_utc_100ns(
            source_100ns, std::chrono::steady_clock::now());
        if (mapped.valid) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    expect(mapped.valid && mapped.sample_count >= 3 &&
               mapped.source_session_id != 0 &&
               mapped.uncertainty_ms >= 0.0,
           "真实 UDP 回环必须建立带 session、RTT 与 uncertainty 的有效映射");

    client.close();
    stop.store(true, std::memory_order_release);
    server_thread.join();
    server.close();
    expect(server_ok.load(std::memory_order_acquire),
           "源机时钟服务回环期间不得发生协议或套接字失败");
}

thread_local std::array<std::uint64_t, 2> exchange_utc{};
thread_local std::size_t exchange_clock_calls = 0;

std::uint64_t read_exchange_utc() noexcept {
    const auto index = exchange_clock_calls++;
    return exchange_utc[index < exchange_utc.size() ? index : 1];
}

void test_server_recovers_after_invalid_exchange() {
    struct Case {
        const char* name;
        std::uint64_t received;
        std::uint64_t sent;
        bool response_expected;
    };
    constexpr std::array cases{
        Case{"回拨", 2'000'000, 1'000'000, false},
        Case{"无效接收时间", 0, 1'000'000, false},
        Case{"无效发送时间", 1'000'000, 0, false},
        Case{"正向时间", 1'000'000, 2'000'000, true},
        Case{"相等时间", 1'000'000, 1'000'000, true},
    };
    for (const auto& test : cases) {
        const auto port = reserve_loopback_port();
        expect(port != 0, "交换恢复回归必须取得本机临时端口");
        if (!port) continue;
        clock_sync::Server server;
        expect(clock_sync::detail::ServerTestAccess::set_utc_now(
                   server, read_exchange_utc),
               "未打开的独立Server必须能设置内部测试时钟");
        clock_sync::ServerConfig config;
        config.bind_url = "udp://127.0.0.1:" + std::to_string(port);
        const bool opened = server.open(config);
        expect(opened, "实际时钟服务必须打开本机环回端点");
        if (!opened) continue;
        expect(!clock_sync::detail::ServerTestAccess::set_utc_now(
                   server, read_exchange_utc),
               "已打开Server不能修改内部读取函数");
        struct SocketOwner {
            SOCKET handle = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            ~SocketOwner() {
                if (handle != INVALID_SOCKET) closesocket(handle);
            }
        } peer;
        expect(peer.handle != INVALID_SOCKET, "交换恢复回归必须创建UDP请求端");
        if (peer.handle == INVALID_SOCKET) continue;
        sockaddr_in target{};
        target.sin_family = AF_INET;
        target.sin_port = htons(port);
        target.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        bool alive = true;
        std::uint64_t session = 0;
        const auto exchange = [&](std::uint64_t id, std::uint64_t received,
                                  std::uint64_t sent) {
            // 与正式CLI一致：serve_once=false后停止服务，不人为再次调用恢复。
            if (!alive) return false;
            exchange_utc = {received, sent};
            exchange_clock_calls = 0;
            clock_sync::detail::Request request{id, 9'000'000};
            std::array<std::uint8_t, clock_sync::detail::kRequestBytes> packet{};
            expect(clock_sync::detail::serialize_request(request, packet),
                   "回归必须发送实际协议编码的合法请求");
            const auto sent_bytes = sendto(
                peer.handle, reinterpret_cast<const char*>(packet.data()),
                static_cast<int>(packet.size()), 0,
                reinterpret_cast<const sockaddr*>(&target), sizeof(target));
            expect(sent_bytes == static_cast<int>(packet.size()),
                   "回归请求必须实际发送到UDP环回端点");
            alive = server.serve_once(1000);
            expect(exchange_clock_calls == 2,
                   "实际服务必须分别读取接收和发送UTC");
            fd_set readable;
            FD_ZERO(&readable);
            FD_SET(peer.handle, &readable);
            timeval timeout{0, 100'000};
            const int available = select(0, &readable, nullptr, nullptr, &timeout);
            expect(available != SOCKET_ERROR, "响应可读性检查不得失败");
            if (available != 1) return false;
            std::array<std::uint8_t, clock_sync::detail::kResponseBytes> reply{};
            const auto size = recv(peer.handle, reinterpret_cast<char*>(reply.data()),
                                   static_cast<int>(reply.size()), 0);
            clock_sync::detail::Response response;
            const bool valid = size == static_cast<int>(reply.size()) &&
                clock_sync::detail::parse_response(reply, response);
            expect(valid && response.request_id == id &&
                       response.requester_send_steady_ns == request.requester_send_steady_ns &&
                       response.source_receive_utc_ns == received &&
                       response.source_send_utc_ns == sent,
                   "实际响应必须保留原始时间戳与请求身份，不能钳位或伪造");
            if (session == 0) session = response.source_session_id;
            expect(session != 0 && response.source_session_id == session,
                   "丢弃坏交换不能重启或改变健康服务session");
            return valid;
        };
        expect(exchange(1, 500'000, 500'100), "故障前健康交换必须正常响应");
        const bool response = exchange(2, test.received, test.sent);
        expect(response == test.response_expected,
               std::string(test.name) + "：只允许时间戳合法的响应发出");
        const bool survived = alive;
        const bool recovered = exchange(3, 3'000'000, 3'000'100);
        expect(survived && recovered && server.last_error().empty(),
               std::string(test.name) + "：单次时间异常不能使服务退出，后续必须恢复响应");
        std::cout << test.name << ": response=" << response
                  << " survived=" << survived << " recovered=" << recovered << '\n';
    }
    clock_sync::Server closed;
    expect(!closed.serve_once(0) && !closed.last_error().empty(),
           "尚未打开的Server仍须返回失败，不能吞掉真正的生命周期错误");
}

void test_integer_anchor_high_epoch_precision() {
    clock_sync::detail::AffineMapper mapper;
    constexpr std::uint64_t kEpochBase = 1'770'000'000'000'000'000ULL;
    constexpr std::uint64_t kLocalBase = 50'000'000'000ULL;
    for (int i = 0; i < 6; ++i) {
        const std::uint64_t delta = static_cast<std::uint64_t>(i) * 250'000'000ULL;
        const std::uint64_t half_rtt = (i == 2) ? 100'000ULL : 200'000ULL + static_cast<std::uint64_t>(i) * 10'000ULL;
        clock_sync::detail::Sample sample;
        sample.source_session_id = 42;
        sample.requester_send_steady_ns = kLocalBase + delta - half_rtt;
        sample.requester_receive_steady_ns = kLocalBase + delta + half_rtt;
        sample.source_receive_utc_ns = kEpochBase + delta;
        sample.source_send_utc_ns = kEpochBase + delta + 1'000ULL;
        expect(mapper.add_sample(sample), "高纪元纳秒样本必须被接受");
    }
    const auto now = std::chrono::steady_clock::time_point(
        std::chrono::nanoseconds(static_cast<std::int64_t>(kLocalBase + 1'300'000'000ULL)));
    const auto zero_query = mapper.map_utc_ns(0, now, std::chrono::seconds(2));
    expect(!zero_query.valid && zero_query.status != clock_sync::MappingStatus::VALID,
           "已拟合状态下 source_utc_ns==0 不得返回 VALID");
    const std::uint64_t query_src = kEpochBase + 750'000'123ULL;
    const auto m1 = mapper.map_utc_ns(query_src, now, std::chrono::seconds(2));
    const auto m2 = mapper.map_utc_ns(query_src, now, std::chrono::seconds(2));
    expect(m1.valid && m2.valid && m1.local_time == m2.local_time,
           "缓存拟合参数多次映射必须返回完全一致结果");
    const auto mapped_ns = static_cast<std::int64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(m1.local_time.time_since_epoch()).count());
    const std::int64_t expected_ns = static_cast<std::int64_t>(kLocalBase + 750'000'123ULL - 500ULL);
    expect(std::llabs(mapped_ns - expected_ns) < 50,
           "整数锚点映射在 1.77e18 Unix 纳秒下误差必须 < 50 ns");
}

} // namespace

int main() {
    test_protocol_round_trip();
    test_affine_mapping_and_expiry();
    test_mapping_signed_nanosecond_boundary();
    test_integer_anchor_high_epoch_precision();
    test_client_server_loopback();
    test_server_recovers_after_invalid_exchange();
    if (failures != 0) {
        std::cerr << "时钟同步测试失败数: " << failures << '\n';
        return 1;
    }
    std::cout << "时钟同步测试全部通过。\n";
    return 0;
}
