// The console's half of src/libs/network/online_socket.cpp, whose own needs a curl with WebSockets.
#include <algorithm>
#include <chrono>
#include <iterator>
#include <spdlog/spdlog.h>
#include <utility>

#include "../../../src/libs/network/http.h"
#include "../../../src/libs/network/network.h"
#include "../../../src/libs/network/online_socket.h"
#include "http_connection.h"
#include "sockets.h"
#include "web_socket.h"

#if defined(NETWORK_ENABLED)
namespace {
    using Clock = std::chrono::steady_clock;

    constexpr auto PING_EVERY = std::chrono::seconds(2);
    constexpr auto PAUSE = std::chrono::milliseconds(8);

    // `mutex` guards the two boxes.
    void carry(WebSocket& socket, std::mutex& mutex, std::vector<std::string>& outbox, std::vector<std::string>& inbox,
               const std::stop_token& stop) {
        auto last_ping = Clock::now();
        bool greeted = false;
        std::stop_token cancel = stop;
        while (true) {
            // Read before the queue is taken, so that nothing sent before close() is left in it.
            const bool leaving = stop.stop_requested() || http_connection::closing();
            std::vector<std::string> pending;
            {
                std::scoped_lock lock(mutex);
                pending.swap(outbox);
            }
            for (size_t i = 0; i < pending.size(); i++) {
                if (!socket.send_text(pending[i], cancel, i + 1 < pending.size())) {
                    return;
                }
                cancel = {};
                greeted = true;
            }
            if (greeted && Clock::now() - last_ping >= PING_EVERY) {
                if (!socket.send_ping()) {
                    return;
                }
                last_ping = Clock::now();
            }
            if (leaving) {
                socket.send_close();
                break;
            }
            std::vector<std::string> messages;
            const bool open = socket.receive(messages);
            if (!messages.empty()) {
                std::scoped_lock lock(mutex);
                inbox.insert(inbox.end(), std::make_move_iterator(messages.begin()),
                             std::make_move_iterator(messages.end()));
            }
            if (!open) {
                break;
            }
            if (messages.empty() && pending.empty()) {
                std::this_thread::sleep_for(PAUSE);
            }
        }
        const auto& [trips, sum_ms, worst_ms] = socket.round_trips();
        spdlog::info("Online: match connection closed; there and back {:.0f} ms, at worst {:.0f} ms, in {} tries",
                     sum_ms / std::max(trips, 1), worst_ms, trips);
    }
} // namespace
#endif

bool OnlineSocket::available() {
#if defined(NETWORK_ENABLED)
    return network.is_online();
#else
    return false;
#endif
}

void OnlineSocket::run(const std::stop_token& stop, const std::string& access_code) {
#if defined(NETWORK_ENABLED)
    if (!sockets::acquire()) {
        state_ = State::CLOSED;
        return;
    }
    {
        const sockets::Match match;
        try {
            WebSocket socket; // closed before the sockets are given back
            if (socket.connect(network_endpoint_url("/online/ws?access_code=" + http::url_encode(access_code)),
                               network_signed_header_lines("GET", "/online/ws", {{"access_code", access_code}}),
                               stop)) {
                state_ = State::OPEN;
                socket.hurry_on(stop);
                carry(socket, mutex, outbox, inbox, stop);
            }
        } catch (const std::exception& error) { // no memory: the match is lost, the game is not
            spdlog::error("Online: the match connection ended: {}", error.what());
        }
        sockets::release();
    } // the end of the match tells the program's end that nothing here runs any more
#else
    (void)stop;
    (void)access_code;
#endif
    state_ = State::CLOSED;
}
