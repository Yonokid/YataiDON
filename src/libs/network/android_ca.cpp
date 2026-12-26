#include "android_ca.h"

#if defined(__ANDROID__)

#include <cstdio>
#include <fstream>
#include <iterator>
#include <spdlog/spdlog.h>
#include <string>

#include "../gfx/sdl_compat.h"

namespace {

    std::string read_bundled_cacert() {
        SDL_IOStream* io = SDL_IOFromFile("cacert.pem", "r");
        if (!io) {
            spdlog::error("Failed to open bundled cacert.pem asset");
            return std::string{};
        }
        Sint64 size = SDL_GetIOSize(io);
        if (size <= 0) {
            SDL_CloseIO(io);
            return std::string{};
        }
        std::string buf(static_cast<std::size_t>(size), '\0');
        const std::size_t read = SDL_ReadIO(io, buf.data(), static_cast<std::size_t>(size));
        SDL_CloseIO(io);
        if (read != static_cast<std::size_t>(size)) {
            spdlog::error("Truncated read of bundled cacert.pem ({} of {} bytes)", read, size);
            return std::string{};
        }
        return buf;
    }

    // libcurl on Android has no system CA store to fall back on; extract the
    // CURLOPT_CAINFO at it.
    std::string ca_bundle_path() {
        static const std::string path = [] {
            // Store in app-private storage; external storage (/sdcard/...) is
            // writable by other apps, which would let them substitute a rogue
            // trust anchor for every HTTPS request.
            const std::string out_path = std::string(SDL_GetPrefPath("YataiDON", "certs")) + "cacert.pem";
            std::ifstream existing(out_path, std::ios::binary);
            const std::string current{std::istreambuf_iterator<char>(existing), {}};
            existing.close();
            const std::string bundled = read_bundled_cacert();
            if (!bundled.empty() && current != bundled) {
                const std::string part = out_path + ".part";
                std::ofstream out(part, std::ios::binary | std::ios::trunc);
                out << bundled;
                out.close();
                if (out && std::rename(part.c_str(), out_path.c_str()) == 0) {
                    return out_path;
                }
                spdlog::error("Failed to write cacert.pem to {}", out_path);
            }
            return current.empty() ? std::string{} : out_path;
        }();
        return path;
    }

} // namespace

std::string android_ca_path() {
    return ca_bundle_path();
}

cpr::SslOptions android_ca() {
    const std::string& path = ca_bundle_path();
    if (path.empty()) {
        spdlog::error("No CA bundle available; TLS verification cannot be configured");
    }
    return cpr::Ssl(cpr::ssl::CaInfo{path}, cpr::ssl::VerifyPeer{true}, cpr::ssl::VerifyHost{true});
}

#endif
