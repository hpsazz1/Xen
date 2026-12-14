#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include "runtime/runtime.h"
#include "weapon/weapon.h"
#include <WinSock2.h>
#include <WS2tcpip.h>
#ifdef ERROR
#undef ERROR
#endif

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <thread>

namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}
std::uint16_t reserve_port() {
    const SOCKET handle = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    require(handle != INVALID_SOCKET, "reserve socket");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int length = sizeof(address);
    require(bind(handle, reinterpret_cast<sockaddr*>(&address), length) == 0 &&
                getsockname(handle, reinterpret_cast<sockaddr*>(&address), &length) == 0,
            "reserve loopback port");
    closesocket(handle);
    return ntohs(address.sin_port);
}
nlohmann::json payload(std::int64_t timestamp) {
    return {
        {"provider", {{"appid", 730}, {"steamid", "76561198000000000"},
                      {"timestamp", timestamp}}},
        {"map", {{"phase", "live"}}},
        {"round", {{"phase", "live"}}},
        {"player", {{"steamid", "76561198000000000"}, {"activity", "playing"},
                    {"team", "CT"}, {"state", {{"health", 100}}},
                    {"weapons", {{"weapon_0", {{"name", "weapon_ak47"},
                        {"state", "active"}, {"ammo_clip", 30},
                        {"ammo_clip_max", 30}, {"ammo_reserve", 90}}}}}}},
    };
}
bool post(std::uint16_t port, const nlohmann::json& value) {
    const SOCKET connection = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (connection == INVALID_SOCKET) return false;
    struct Close {
        SOCKET value;
        ~Close() { closesocket(value); }
    } close{connection};
    DWORD timeout = 250;
    if (setsockopt(connection, SOL_SOCKET, SO_RCVTIMEO,
                   reinterpret_cast<const char*>(&timeout),
                   sizeof(timeout)) != 0) {
        return false;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    if (connect(connection, reinterpret_cast<sockaddr*>(&address),
                sizeof(address)) != 0) {
        return false;
    }
    const auto body = value.dump();
    const auto request =
        "POST /gsi HTTP/1.1\r\nHost: 127.0.0.1\r\n"
        "Content-Type: application/json\r\nContent-Length: " +
        std::to_string(body.size()) + "\r\n\r\n" + body;
    std::size_t sent = 0;
    while (sent < request.size()) {
        const int size = send(connection, request.data() + sent,
                              static_cast<int>(request.size() - sent), 0);
        if (size <= 0) return false;
        sent += static_cast<std::size_t>(size);
    }
    char response[256]{};
    const int size = recv(connection, response, sizeof(response), 0);
    return size > 0 &&
        std::string_view(response, static_cast<std::size_t>(size))
            .starts_with("HTTP/1.1 200 OK");
}
} // namespace

int main() {
    WSADATA wsa{};
    require(WSAStartup(MAKEWORD(2, 2), &wsa) == 0, "WSAStartup");
    auto gsi = std::make_shared<weapon::GsiReceiver>();
    weapon::GsiConfig config;
    config.enabled = true;
    config.bind_address = "127.0.0.1";
    config.ttl_ms = 1000;
    config.request_timeout_ms = 100;
    bool started = false;
    for (int attempt = 0; attempt < 8 && !started; ++attempt) {
        config.port = reserve_port();
        started = gsi->start(config);
    }
    require(started, "GSI receiver start");

    Runtime runtime(gsi);
    const auto timestamp = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    require(post(config.port, payload(timestamp)), "actual GSI HTTP request");

    weapon::WeaponSnapshot weapon;
    for (int attempt = 0; attempt < 50; ++attempt) {
        weapon = runtime.snapshot().weapon_snapshot;
        if (weapon.canonical_id == "ak47") break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const auto snapshot = runtime.snapshot();
    require(snapshot.state == RuntimeState::STOPPED,
            "Runtime remains stopped");
    require(snapshot.weapon_snapshot.raw_name == "weapon_ak47" &&
                snapshot.weapon_snapshot.canonical_id == "ak47" &&
                snapshot.weapon_snapshot.valid,
            "stopped Runtime still exposes current GSI weapon for display");
    require(!snapshot.output_armed && snapshot.mouse_commands == 0 &&
                snapshot.mouse_status == MouseStatus::CLOSED,
            "stopped GSI visibility does not arm output");

    gsi->stop();
    WSACleanup();
    std::cout << "Runtime stopped-state GSI weapon snapshot passed\n";
    return 0;
}
