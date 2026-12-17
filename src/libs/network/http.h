#pragma once

#include <fstream>
#include <stop_token>
#include <string>

namespace http {

    struct Response {
        int status = 0; // 0: no answer
        std::string body;
    };

    Response get(const std::string& url, int timeout_ms);

    // Writes the body to out; true only for a complete 200
    bool download(const std::string& url, std::ofstream& out, const std::stop_token& stop = {});

} // namespace http
