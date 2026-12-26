#pragma once

#include <cctype>
#include <fstream>
#include <stop_token>
#include <string>

namespace http {

    struct Response {
        int status = 0; // 0: no answer
        std::string body;
    };

    Response get(const std::string& url, int timeout_ms, int stall_s = 0);

    // Writes the body to out; true only for a complete 200
    bool download(const std::string& url, std::ofstream& out, const std::stop_token& stop = {});

    inline std::string url_encode(const std::string& path) {
        static constexpr char hex[] = "0123456789ABCDEF";
        std::string out;
        for (unsigned char c : path) {
            if (std::isalnum(c) || c == '/' || c == '-' || c == '.' || c == '_' || c == '~') {
                out += static_cast<char>(c);
            } else {
                out += '%';
                out += hex[c >> 4];
                out += hex[c & 15];
            }
        }
        return out;
    }

} // namespace http
