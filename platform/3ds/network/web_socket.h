#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// RFC 6455 over a curl connection: devkitPro's curl is built without its own. For one thread; only connect waits for
// the other side.
class WebSocket {
public:
    WebSocket() = default;
    ~WebSocket();
    WebSocket(const WebSocket&) = delete;
    WebSocket& operator=(const WebSocket&) = delete;

    bool connect(const std::string& url, const std::vector<std::string>& headers, const std::stop_token& stop);
    // False once the connection is lost or, for a message only half sent, on `stop`. `more`: another one follows at
    // once.
    bool send_text(std::string_view text, const std::stop_token& stop = {}, bool more = false);
    void hurry_on(std::stop_token stop) { leaving = std::move(stop); }
    bool send_pong(std::string_view payload = {});
    void send_close();
    bool send_ping();
    struct RoundTrips {
        int count = 0;
        double sum_ms = 0.0, worst_ms = 0.0;
    };
    const RoundTrips& round_trips() const { return trips; }
    // Pings are answered here.
    bool receive(std::vector<std::string>& messages);

private:
    bool send_frame(uint8_t opcode, std::string_view payload, const std::stop_token& stop, bool more = false);
    bool send_raw(const char* data, size_t size, const std::stop_token& stop);
    bool read_some(bool& nothing);

    void* curl = nullptr;
    std::string received;
    size_t taken = 0;
    std::string message;
    std::array<char, 4096> unsent;
    size_t filled = 0;
    std::stop_token leaving;
    RoundTrips trips;
    uint32_t pings = 0;
    std::chrono::steady_clock::time_point pinged_at;
    std::optional<std::chrono::steady_clock::time_point> silent_since;
    std::optional<std::chrono::steady_clock::time_point> leave_at;
};
