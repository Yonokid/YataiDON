#include <cpr/cpr.h>
#include <curl/curl.h>

#include "android_ca.h"
#include "http.h"

namespace http {

    namespace {

        cpr::Session& session() { // one per worker thread, so its connections are reused
            thread_local cpr::Session s;
            thread_local const bool ready = [] {
#if defined(__ANDROID__)
                s.SetOption(android_ca());
                curl_easy_setopt(s.GetCurlHolder()->handle, CURLOPT_SSL_EC_CURVES, "X25519:P-256:P-384");
#endif
                curl_easy_setopt(s.GetCurlHolder()->handle, CURLOPT_ACCEPT_ENCODING, "");
                s.SetConnectTimeout(cpr::ConnectTimeout{5000});
                return true;
            }();
            (void)ready;
            return s;
        }

    } // namespace

    Response get(const std::string& url, int timeout_ms, int stall_s) {
        cpr::Session& s = session();
        s.SetUrl(cpr::Url{url});
        s.SetTimeout(cpr::Timeout{timeout_ms});
        s.SetLowSpeed(cpr::LowSpeed{stall_s > 0 ? 100 : 0, stall_s});
        s.SetProgressCallback(cpr::ProgressCallback{[](auto, auto, auto, auto, intptr_t) { return true; }});
        const cpr::Response r = s.Get();
        return {r.error.code == cpr::ErrorCode::OK ? static_cast<int>(r.status_code) : 0, r.text};
    }

    bool download(const std::string& url, std::ofstream& out, const std::stop_token& stop) {
        cpr::Session& s = session();
        s.SetUrl(cpr::Url{url});
        s.SetTimeout(cpr::Timeout{0});
        s.SetLowSpeed(cpr::LowSpeed{100, 30});
        s.SetProgressCallback(
            cpr::ProgressCallback{[stop](auto, auto, auto, auto, intptr_t) { return !stop.stop_requested(); }});
        const cpr::Response r = s.Download(out);
        return r.status_code == 200 && r.error.code == cpr::ErrorCode::OK && out;
    }

} // namespace http
