#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <ostream>
#include <string>
#include <vector>

typedef void CURL;
typedef void CURLM;

// A file over several connections: the console lets only 32 kB be on their way, which at 120 ms makes 240 kB/s each.
class HttpPieces {
public:
    static constexpr size_t LANES = 6;
    static constexpr size_t PIECE = 128 * 1024;

    struct File {
        std::string url;
        uint64_t from = 0;
        std::atomic<uint64_t>* size = nullptr;
    };
    struct Result {
        int status = 0; // 200 only when all of it is written; 0: no answer, or it broke off
        uint64_t bytes = 0;
        size_t lanes = 0;
        std::string error;
    };

    HttpPieces() = default;
    HttpPieces(const HttpPieces&) = delete;
    HttpPieces& operator=(const HttpPieces&) = delete;
    ~HttpPieces();

    Result fetch(const File& file, std::ostream& out, const std::function<bool()>& go_on);

private:
    struct Lane {
        CURL* curl = nullptr;
        HttpPieces* owner = nullptr;
        size_t index = 0;
        std::string body;
        uint64_t first = 0, total = 0;
        bool busy = false, used = false;
    };
    static size_t take_header(const char* data, size_t size, size_t count, void* lane);
    static size_t take_body(const char* data, size_t size, size_t count, void* lane);
    bool start(Lane& lane, size_t index);
    void ended(Lane& lane, int code);
    void piece_failed(size_t index, int status, std::string why);
    void write_ready();
    size_t pieces() const;
    size_t size_of(size_t index) const;
    bool more_to_start() const;

    CURLM* multi = nullptr;
    std::array<Lane, LANES> lanes;

    const File* file = nullptr;
    std::ostream* out = nullptr;
    Result result;
    std::string address;
    uint64_t total = 0;
    size_t next = 0, written = 0;
    std::map<size_t, std::string> ready;
    std::map<size_t, int> failed;
    std::vector<size_t> again;
    std::chrono::steady_clock::time_point not_before;
    bool in_one = false; // the server knows no pieces: the first answer is the whole file, and written as it comes
    uint64_t passed = 0;
    bool over = false;
};
