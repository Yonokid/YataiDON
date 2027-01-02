#include "online_socket.h"

#include <chrono>
#include <cstring>
#include <spdlog/spdlog.h>
#include <system_error>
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
    try {
        worker = std::jthread([this, access_code](const std::stop_token& stop) { run(stop, access_code); });
    } catch (const std::system_error& e) { // a console's limit: the match is left, not the game
        spdlog::warn("Online: no thread for the connection: {}", e.what());
        state_ = State::CLOSED;
    }
}

#if defined(__3DS__)
// available() and run() are in platform/3ds/network/online_socket_3ds.cpp: the console's curl has no WebSockets.
#elif defined(NETWORK_ENABLED)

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

    struct ConnectLimit {
        std::stop_token stop;
        std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    };

    int connect_progress(void* data, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
        const auto* limit = static_cast<const ConnectLimit*>(data);
        return limit->stop.stop_requested() || std::chrono::steady_clock::now() > limit->deadline;
    }

    bool send_all(CURL* curl, const std::string& data, unsigned flags, const std::stop_token& cancel = {}) {
        size_t offset = 0;
        int stalls = 0;
        do {
            if (cancel.stop_requested()) {
                return false;
            }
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
            stalls = 0;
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

    ConnectLimit limit{stop};
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, connect_progress);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &limit);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    CURLcode rc = curl_easy_perform(curl);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 1L);
    if (rc != CURLE_OK) {
        spdlog::warn("Online: connect failed ({})", curl_easy_strerror(rc));
    } else {
        state_ = State::OPEN;
        std::string frame;
        std::vector<char> buffer(64 * 1024);
        bool open = true;
        std::stop_token cancel = stop;
        auto last_send = std::chrono::steady_clock::now();
        while (open) {
            // read before the queue is taken, so that nothing sent before close() is left in it
            const bool closing = stop.stop_requested();
            std::vector<std::string> pending;
            {
                std::scoped_lock lock(mutex);
                pending.swap(outbox);
            }
            for (const auto& msg : pending) {
                if (!(open = send_all(curl, msg, CURLWS_TEXT, cancel))) {
                    break;
                }
                cancel = {};
            }
            const auto now = std::chrono::steady_clock::now();
            if (!pending.empty()) {
                last_send = now;
            } else if (open && now - last_send >= KEEPALIVE) {
                open = send_all(curl, "", CURLWS_PONG);
                last_send = now;
            }
            if (closing) {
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
