#include "web_socket.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <curl/curl.h>
#include <random>
#include <spdlog/spdlog.h>
#include <thread>

#include "http_connection.h"

namespace {
    using Clock = std::chrono::steady_clock;

    constexpr auto CONNECT_LIMIT = std::chrono::seconds(20);
    constexpr auto SEND_STALL_LIMIT = std::chrono::seconds(10);
    constexpr auto LEAVE_LIMIT = std::chrono::seconds(3);
    // Without an answer to a ping the other side is gone: switched-off Wi-Fi tells nobody.
    constexpr auto SILENCE_LIMIT = std::chrono::seconds(15);
    constexpr size_t MESSAGE_LIMIT = 2 * 1024 * 1024;
    constexpr size_t CHUNK = 4096;

    constexpr uint8_t TEXT = 1, BINARY = 2, CLOSE = 8, PING = 9, PONG = 10;
    constexpr uint8_t LAST_PART = 0x80, MASKED = 0x80;

    struct ConnectLimit {
        const std::stop_token& stop;
        Clock::time_point deadline;
        bool over() const { return stop.stop_requested() || http_connection::closing() || Clock::now() > deadline; }
    };

    int has_to_end(void* limit, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
        return static_cast<const ConnectLimit*>(limit)->over();
    }

    uint32_t random_bits() {
        static thread_local std::mt19937 generator(std::random_device{}());
        return generator();
    }

    std::string random_key() { // 16 bytes in base64, as the protocol wants it
        static constexpr char DIGITS[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string key;
        for (int i = 0; i < 21; i++) {
            key += DIGITS[random_bits() % 64];
        }
        key += DIGITS[(random_bits() % 4) * 16]; // the last digit holds two bits of the 128
        return key + "==";
    }
} // namespace

WebSocket::~WebSocket() {
    if (curl != nullptr) {
        curl_easy_cleanup(curl);
    }
}

bool WebSocket::connect(const std::string& url, const std::vector<std::string>& headers, const std::stop_token& stop) {
    const ConnectLimit limit{stop, Clock::now() + CONNECT_LIMIT};
    curl = http_connection::open();
    if (curl == nullptr) {
        return false;
    }
    http_connection::set_up(curl);
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_CONNECT_ONLY, 1L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, has_to_end);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &limit);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    const CURLcode result = curl_easy_perform(curl);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 1L);
    if (result != CURLE_OK) {
        spdlog::warn("Online: connect failed ({})", http_connection::explain(curl, result));
        return false;
    }

    const size_t host = url.find("://") + 3;
    const size_t path = std::min(url.find('/', host), url.size());
    std::string request = "GET " + (path < url.size() ? url.substr(path) : "/") +
                          " HTTP/1.1\r\nHost: " + url.substr(host, path - host) +
                          "\r\nUser-Agent: YataiDON-3DS\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                          "Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: " +
                          random_key() + "\r\n";
    for (const std::string& line : headers) {
        request += line + "\r\n";
    }
    request += "\r\n";
    if (!send_raw(request.data(), request.size(), stop)) {
        return false;
    }
    size_t end;
    while ((end = received.find("\r\n\r\n")) == std::string::npos) {
        bool nothing = false;
        if (limit.over() || received.size() > 64 * 1024 || !read_some(nothing)) {
            spdlog::warn("Online: the server did not answer the connection");
            return false;
        }
        if (nothing) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    // Sec-WebSocket-Accept is not checked: it is there to tell a server from a cache in between, which TLS rules out.
    const std::string status = received.substr(0, received.find("\r\n"));
    if (!status.starts_with("HTTP/1.1 101")) {
        spdlog::warn("Online: the server refused the connection ({})", status);
        return false;
    }
    taken = end + 4;
    spdlog::info("Online: connected for a match");
    return true;
}

bool WebSocket::send_raw(const char* data, size_t size, const std::stop_token& stop) {
    auto last_progress = Clock::now();
    while (size > 0) {
        size_t sent = 0;
        // After CURLE_AGAIN mbedTLS wants the same bytes again, which they are.
        const CURLcode result = curl_easy_send(curl, data, size, &sent);
        if (result != CURLE_OK && result != CURLE_AGAIN) {
            spdlog::warn("Online: send failed ({})", curl_easy_strerror(result));
            return false;
        }
        data += sent;
        size -= sent;
        if (leaving.stop_requested() || http_connection::closing()) {
            if (!leave_at) {
                leave_at = Clock::now() + LEAVE_LIMIT;
            } else if (size > 0 && Clock::now() > *leave_at) {
                spdlog::warn("Online: left with messages unsent");
                return false;
            }
        }
        if (sent > 0) {
            last_progress = Clock::now();
        } else if (stop.stop_requested() || Clock::now() - last_progress > SEND_STALL_LIMIT) {
            return false;
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    return true;
}

bool WebSocket::send_frame(uint8_t opcode, std::string_view payload, const std::stop_token& stop, bool more) {
    const auto flush = [&] { return send_raw(unsent.data(), std::exchange(filled, 0), stop); };
    if (filled + 14 > unsent.size() && !flush()) {
        return false;
    }
    const auto put = [&](uint64_t byte) { unsent[filled++] = static_cast<char>(byte & 0xFF); };
    put(LAST_PART | opcode);
    if (payload.size() < 126) {
        put(MASKED | payload.size());
    } else {
        const bool wide = payload.size() > 0xFFFF;
        put(MASKED | (wide ? 127 : 126));
        for (int shift = wide ? 56 : 8; shift >= 0; shift -= 8) {
            put(static_cast<uint64_t>(payload.size()) >> shift);
        }
    }
    const uint32_t mask = random_bits();
    for (int i = 0; i < 4; i++) {
        put(mask >> (8 * i));
    }
    for (size_t i = 0; i < payload.size(); i++) {
        if (filled == unsent.size() && !flush()) {
            return false;
        }
        put(static_cast<uint8_t>(payload[i]) ^ (mask >> (8 * (i % 4))));
    }
    return more || flush();
}

bool WebSocket::send_text(std::string_view text, const std::stop_token& stop, bool more) {
    return send_frame(TEXT, text, stop, more);
}

bool WebSocket::send_pong(std::string_view payload) {
    return send_frame(PONG, payload, {});
}

bool WebSocket::send_ping() {
    pings++;
    pinged_at = Clock::now();
    silent_since = silent_since.value_or(pinged_at);
    return send_frame(PING, {reinterpret_cast<const char*>(&pings), sizeof(pings)}, {});
}

void WebSocket::send_close() {
    send_frame(CLOSE, {"\x03\xE8", 2}, {}); // 1000: done
}

bool WebSocket::read_some(bool& nothing) {
    if (taken > 0) {
        received.erase(0, taken);
        taken = 0;
    }
    std::array<char, CHUNK> chunk;
    size_t got = 0;
    const CURLcode result = curl_easy_recv(curl, chunk.data(), chunk.size(), &got);
    nothing = result == CURLE_AGAIN;
    if (got > 0) {
        silent_since.reset();
    } else if (nothing && silent_since && Clock::now() - *silent_since > SILENCE_LIMIT) {
        spdlog::warn("Online: the other side has gone silent");
        return false;
    }
    received.append(chunk.data(), got);
    return nothing || (result == CURLE_OK && got > 0); // none without an error: the other side has hung up
}

bool WebSocket::receive(std::vector<std::string>& messages) {
    for (;;) {
        for (;;) {
            const auto byte = [&](size_t i) { return static_cast<uint8_t>(received[taken + i]); };
            const size_t there = received.size() - taken;
            if (there < 2) {
                break;
            }
            const uint8_t opcode = byte(0) & 0x0F;
            uint64_t length = byte(1) & 0x7F;
            const size_t wide = length == 127 ? 8 : length == 126 ? 2 : 0;
            const size_t head = 2 + wide;
            if (there < head) {
                break;
            }
            if (wide > 0) {
                length = 0;
                for (size_t i = 0; i < wide; i++) {
                    length = length << 8 | byte(2 + i);
                }
            }
            if ((byte(1) & MASKED) != 0 || length > MESSAGE_LIMIT || message.size() + length > MESSAGE_LIMIT) {
                spdlog::warn("Online: the server sent what is not a message");
                return false;
            }
            if (there - head < length) {
                received.reserve(taken + head + length);
                break;
            }
            const std::string_view payload(received.data() + taken + head, length);
            if (opcode == CLOSE) {
                return false;
            }
            if (opcode == PING) {
                if (!send_pong(payload)) {
                    return false;
                }
            } else if (opcode == PONG) {
                if (payload == std::string_view(reinterpret_cast<const char*>(&pings), sizeof(pings))) {
                    const double ms = std::chrono::duration<double, std::milli>(Clock::now() - pinged_at).count();
                    trips = {trips.count + 1, trips.sum_ms + ms, std::max(trips.worst_ms, ms)};
                }
            } else if (opcode <= BINARY) {
                message += payload;
                if ((byte(0) & LAST_PART) != 0) {
                    messages.push_back(std::move(message));
                    message.clear();
                }
            }
            taken += head + length;
        }
        bool nothing = false;
        if (!read_some(nothing)) {
            return false;
        }
        if (nothing) {
            return true;
        }
    }
}
