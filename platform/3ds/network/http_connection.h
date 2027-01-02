#pragma once

#include <chrono>
#include <string>

typedef void CURL;

namespace http_connection {

    inline constexpr long CONNECT_LIMIT_MS = 15000;
    // The server closes an idle connection after 300 s; the game's heartbeat comes every 120.
    inline constexpr long IDLE_S = 280;
    inline constexpr long FILE_STALL_S = 30;

    // curl_easy_init, after what curl and mbedTLS keep for all threads together has been set up once. From then on a
    // handle is its thread's own business, and no two threads have to wait for each other.
    CURL* open();
    // Everything but the address and what to do with the answer. Undone by curl_easy_reset.
    void set_up(CURL* curl);
    std::string explain(CURL* curl, int result);

    int receive_room();

    // What only fetches is given up at once; what hands something in has LAST_WORDS.
    inline constexpr auto LAST_WORDS = std::chrono::seconds(2);
    void game_closes();
    std::chrono::steady_clock::duration closing_for();
    inline bool closing() {
        return closing_for() > std::chrono::steady_clock::duration::zero();
    }

} // namespace http_connection
