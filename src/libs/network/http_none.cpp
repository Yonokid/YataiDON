#include "http.h"

namespace http {

    Response get(const std::string&, int, int) {
        return {};
    }

    bool download(const std::string&, std::ofstream&, const std::stop_token&) {
        return false;
    }

} // namespace http
