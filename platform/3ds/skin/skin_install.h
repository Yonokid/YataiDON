#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

class SkinInstall {
public:
    // `source`: a package's file on the card, its https address, or a folder's address ending with '/'.
    SkinInstall(std::string source, std::string folder, int format);
    ~SkinInstall() = default;

    struct Progress {
        uint64_t done = 0, total = 0;
        double per_second = 0;
        bool trying_again = false;
        bool ended = false;
        std::string error;
        std::string details;
    };
    Progress progress() const;

private:
    void work(const std::stop_token& stop);
    void from_card(const std::stop_token& stop, class SkinUnpacker& to);
    void from_network(const std::stop_token& stop, class SkinUnpacker& to);
    struct Step;
    Step fetch(const std::stop_token& stop, const std::string& url, uint64_t from,
               const std::function<int(const std::string&, uint64_t)>& take);
    Step fetch_package(const std::stop_token& stop, const std::string& url, class SkinUnpacker& to);
    Step fetch_part(const std::stop_token& stop, class SkinUnpacker& to);
    void at(uint64_t done, uint64_t total);
    void end(std::string error, std::string details = {});

    const std::string source, folder;
    const int format;
    mutable std::mutex mutex;
    Progress now; // under mutex, as are the next two
    uint64_t rate_from = 0;
    std::chrono::steady_clock::time_point rate_since{};
    std::jthread thread; // last: it uses all of the above
};
