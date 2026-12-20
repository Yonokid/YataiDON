#include "online_socket.h"

#include <chrono>
#include <cstring>
#include <spdlog/spdlog.h>
#include <utility>

#include "network.h"

void OnlineSocket::send(std::string json) {
    std::scoped_lock lock(mutex);
    outbox.push_back(std::move(json));
}

std::vector<std::string> OnlineSocket::receive() {
    std::scoped_lock lock(mutex);
    return std::exchange(inbox, {});
}

void OnlineSocket::close() {
    if (worker.joinable()) {
        worker.request_stop();
        worker.join();
    }
    std::scoped_lock lock(mutex);
    outbox.clear();
    inbox.clear();
    state_ = State::IDLE;
}

void OnlineSocket::connect(const std::string& access_code) {
    close();
    state_ = State::CONNECTING;
    worker = std::jthread([this, access_code](const std::stop_token& stop) { run(stop, access_code); });
}

#if defined(NETWORK_ENABLED)

#include <curl/curl.h>
#if defined(__ANDROID__)
#include "android_ca.h"
#endif

bool OnlineSocket::available() {
    if (!network.is_online()) {
        return false;
    }
    static const bool has_wss = [] {
        for (const char* const* p = curl_version_info(CURLVERSION_NOW)->protocols; *p; ++p) {
            if (std::strcmp(*p, "wss") == 0) {
                return true;
            }
        }
        return false;
    }();
    return has_wss;
}

namespace {
    constexpr int SEND_STALL_LIMIT = 2000;
    constexpr auto KEEPALIVE = std::chrono::seconds(5);

    bool send_all(CURL* curl, const std::string& data, unsigned flags) {
        size_t offset = 0;
        int stalls = 0;
        do {
            size_t sent = 0;
            CURLcode rc = curl_ws_send(curl, data.data() + offset, data.size() - offset, &sent, 0, flags);
            if (rc == CURLE_AGAIN) {
                if (++stalls > SEND_STALL_LIMIT) {
                    return false;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            if (rc != CURLE_OK) {
                spdlog::warn("Online: send failed ({})", curl_easy_strerror(rc));
                return false;
            }
            offset += sent;
        } while (offset < data.size());
        return true;
    }
} // namespace

void OnlineSocket::run(const std::stop_token& stop, const std::string& access_code) {
    CURL* curl = curl_easy_init();
    if (!curl) {
        state_ = State::CLOSED;
        return;
    }
    char* escaped = curl_easy_escape(curl, access_code.c_str(), static_cast<int>(access_code.size()));
    std::string url = network_endpoint_url(std::string("/online/ws?access_code=") + escaped);
    curl_free(escaped);
    if (url.starts_with("https://")) {
        url.replace(0, 5, "wss");
    } else if (url.starts_with("http://")) {
        url.replace(0, 4, "ws");
    }

    curl_slist* headers = nullptr;
    for (const auto& line : network_signed_header_lines("GET", "/online/ws", {{"access_code", access_code}})) {
        headers = curl_slist_append(headers, line.c_str());
    }
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_CONNECT_ONLY, 2L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 5000L);
#if defined(__ANDROID__)
    const std::string ca = android_ca_path();
    curl_easy_setopt(curl, CURLOPT_CAINFO, ca.c_str());
#endif

    CURLcode rc = curl_easy_perform(curl);
    if (rc != CURLE_OK) {
        spdlog::warn("Online: connect failed ({})", curl_easy_strerror(rc));
    } else {
        state_ = State::OPEN;
        std::string frame;
        std::vector<char> buffer(64 * 1024);
        bool open = true;
        auto last_send = std::chrono::steady_clock::now();
        while (open) {
            std::vector<std::string> pending;
            {
                std::scoped_lock lock(mutex);
                pending.swap(outbox);
            }
            for (const auto& msg : pending) {
                if (!(open = send_all(curl, msg, CURLWS_TEXT))) {
                    break;
                }
            }
            const auto now = std::chrono::steady_clock::now();
            if (!pending.empty()) {
                last_send = now;
            } else if (open && now - last_send >= KEEPALIVE) {
                open = send_all(curl, "", CURLWS_PONG);
                last_send = now;
            }
            if (stop.stop_requested()) {
                break; // queued messages are out first, so a closing finish still lands
            }

            bool idle = pending.empty();
            while (open) {
                size_t got = 0;
                const curl_ws_frame* meta = nullptr;
                rc = curl_ws_recv(curl, buffer.data(), buffer.size(), &got, &meta);
                if (rc == CURLE_AGAIN) {
                    break;
                }
                if (rc != CURLE_OK || (meta && (meta->flags & CURLWS_CLOSE))) {
                    open = false;
                    break;
                }
                idle = false;
                if (!meta || !(meta->flags & (CURLWS_TEXT | CURLWS_BINARY | CURLWS_CONT))) {
                    continue; // ping/pong: curl answers pings itself
                }
                frame.append(buffer.data(), got);
                if (meta->bytesleft == 0 && !(meta->flags & CURLWS_CONT)) {
                    std::scoped_lock lock(mutex);
                    inbox.push_back(std::exchange(frame, {}));
                }
            }
            if (idle) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }
        if (open) {
            send_all(curl, "", CURLWS_CLOSE);
        }
    }
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    state_ = State::CLOSED;
}

#else

bool OnlineSocket::available() {
    return false;
}

void OnlineSocket::run(const std::stop_token&, const std::string&) {
    state_ = State::CLOSED;
}

#endif
