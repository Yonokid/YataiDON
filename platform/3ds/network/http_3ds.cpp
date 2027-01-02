#include "../../../src/libs/network/http.h"
#include "http_client.h"

namespace http {

    Response get(const std::string& url, int timeout_ms, int stall_s) {
        http_client::Answer answer =
            http_client::send({.url = url, .timeout_ms = timeout_ms, .stall_s = stall_s}).get();
        return {answer.status, std::move(answer.body)};
    }

    bool download(const std::string& url, std::ofstream& out, const std::stop_token& stop) {
        return http_client::download(url, out, stop);
    }

} // namespace http
