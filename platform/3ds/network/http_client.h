#pragma once

#include <atomic>
#include <cstdint>
#include <fstream>
#include <future>
#include <ostream>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

// One thread does all requests over one connection that stays open: setting up TLS takes longer than most answers.
namespace http_client {

    struct Request {
        bool post = false;
        std::string url;
        std::vector<std::pair<std::string, std::string>> headers;
        std::string body;
        int timeout_ms = 0;
        int stall_s = 0;
    };

    struct Answer {
        int status = 0;
        std::string body;
        std::string error;
    };

    std::future<Answer> send(Request request);
    // Goes before the requests that are waiting. On the main thread it gives up after timeout_ms.
    Answer ask(Request request);
    struct Download {
        std::string url;
        uint64_t from = 0;
        std::atomic<uint64_t>* size = nullptr;
    };
    // Gives up on `stop`, or after 30 s without anything. Status 200 only when it came whole. `out` and `size` have to
    // last until there is an answer.
    std::future<Answer> start_download(Download what, std::ostream& out, std::stop_token stop);
    // The same, and waits for it: not for the main thread.
    bool download(const std::string& url, std::ofstream& out, const std::stop_token& stop);

    // Returns at once.
    void prepare(const std::string& url);
    // Seconds to add to the console's clock for UTC; 0 as long as no server has answered. Waits for prepare's answer,
    // on the main thread not long.
    int64_t clock_to_utc();

    void stop();

} // namespace http_client
