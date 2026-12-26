#include <cstring>
#include <emscripten/fetch.h>
#include <memory>

#include "http.h"

namespace http {

    namespace {

        using Fetch = std::unique_ptr<emscripten_fetch_t, decltype(&emscripten_fetch_close)>;

        // A synchronous fetch blocks its thread, so this only works off the main thread
        Fetch fetch(const std::string& url, int timeout_ms) {
            emscripten_fetch_attr_t attr;
            emscripten_fetch_attr_init(&attr);
            std::strcpy(attr.requestMethod, "GET");
            attr.attributes = EMSCRIPTEN_FETCH_LOAD_TO_MEMORY | EMSCRIPTEN_FETCH_SYNCHRONOUS;
            attr.timeoutMSecs = timeout_ms;
            return {emscripten_fetch(&attr, url.c_str()), emscripten_fetch_close};
        }

    } // namespace

    Response get(const std::string& url, int timeout_ms, int) {
        const Fetch f = fetch(url, timeout_ms);
        if (!f) {
            return {};
        }
        return {f->status, std::string(f->data, f->numBytes)};
    }

    bool download(const std::string& url, std::ofstream& out, const std::stop_token& stop) {
        if (stop.stop_requested()) {
            return false;
        }
        const Fetch f = fetch(url, 300000);
        if (!f || f->status != 200) {
            return false;
        }
        out.write(f->data, static_cast<std::streamsize>(f->numBytes));
        return !stop.stop_requested() && static_cast<bool>(out);
    }

} // namespace http
