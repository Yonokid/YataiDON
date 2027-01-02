#include "http_connection.h"

#include <atomic>
#include <cerrno>
#include <cstring>
#include <curl/curl.h>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <spdlog/spdlog.h>
#include <sys/socket.h>
#include <unistd.h>

#ifdef __3DS__
#include <mbedtls/aes.h>
#include <mbedtls/ecp.h>
#include <mbedtls/ssl.h>
#endif

extern const unsigned char server_roots_pem_data[];
extern const size_t server_roots_pem_data_size;

namespace http_connection {

    namespace {
        using Clock = std::chrono::steady_clock;

        std::atomic<int> room{0};
        std::atomic<Clock::rep> closing_since{0};

        int receive_buffer(int fd) {
            int size = 0;
            socklen_t length = sizeof(size);
            return getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, &length) == 0 ? size : 0;
        }

        // Before connect: the other side is told of the room then.
        void set_options(int fd) {
            // How much may be on its way before the sender waits for us. Less than the 65535 a TCP header can tell:
            // with 65536 no server ever answered.
            const int size = 32 * 1024;
            const int before = receive_buffer(fd);
            if (before < size && setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size)) != 0) {
                spdlog::warn("Online: no larger receive buffer ({})", std::strerror(errno));
            }
            // With less, a host's folder of songs (half a megabyte) took 9 s.
            if (setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size)) != 0) {
                spdlog::warn("Online: no larger send buffer ({})", std::strerror(errno));
            }
            // devkitPro's curl sets no option on a socket, not this one either: without it a hit in an online match
            // waits until the server has confirmed the packet before it.
            const int at_once = 1;
            if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &at_once, sizeof(at_once)) != 0) {
                spdlog::warn("Online: small packets wait for each other ({})", std::strerror(errno));
            }
            if (room.exchange(receive_buffer(fd)) == 0) {
                spdlog::info("Online: receive buffer {} bytes, {} before", room.load(), before);
            }
        }

        // Connected here, and blocking: on the console a connection begun without blocking is made, but asking the
        // socket whether it was says no.
        curl_socket_t open_socket(void*, curlsocktype, curl_sockaddr* to) {
            const int fd = closing_for() > LAST_WORDS ? -1 : socket(to->family, to->socktype, 0);
            if (fd < 0) {
                return CURL_SOCKET_BAD;
            }
            set_options(fd);
            if (connect(fd, &to->addr, to->addrlen) != 0) {
                close(fd);
                return CURL_SOCKET_BAD;
            }
            return fd;
        }

        int socket_is_connected(void*, curl_socket_t, curlsocktype) {
            return CURL_SOCKOPT_ALREADY_CONNECTED;
        }
    } // namespace

    CURL* open() {
        static std::once_flag once;
        std::call_once(once, [] {
            curl_global_init(CURL_GLOBAL_DEFAULT);
#ifdef __3DS__
            // Tables and lists that mbedTLS fills on their first use, whichever thread that is on.
            mbedtls_aes_context aes;
            mbedtls_aes_init(&aes);
            const unsigned char key[16] = {};
            mbedtls_aes_setkey_enc(&aes, key, 128);
            mbedtls_aes_free(&aes);
            mbedtls_ssl_list_ciphersuites();
            mbedtls_ecp_grp_id_list();
#endif
        });
        return curl_easy_init();
    }

    void set_up(CURL* curl) {
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "YataiDON-3DS");
        curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, static_cast<long>(CURL_HTTP_VERSION_1_1));
        // Looking a name up holds up every other socket (socket_poll.c).
        curl_easy_setopt(curl, CURLOPT_DNS_CACHE_TIMEOUT, 3600L);
        curl_easy_setopt(curl, CURLOPT_IPRESOLVE, static_cast<long>(CURL_IPRESOLVE_V4)); // the console has no IPv6
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, CONNECT_LIMIT_MS);
        curl_easy_setopt(curl, CURLOPT_MAXAGE_CONN, IDLE_S);
        curl_easy_setopt(curl, CURLOPT_SSLVERSION, static_cast<long>(CURL_SSLVERSION_TLSv1_2));
        curl_blob roots{const_cast<unsigned char*>(server_roots_pem_data), server_roots_pem_data_size,
                        CURL_BLOB_NOCOPY};
        curl_easy_setopt(curl, CURLOPT_CAINFO_BLOB, &roots);
        curl_easy_setopt(curl, CURLOPT_OPENSOCKETFUNCTION, open_socket);
        curl_easy_setopt(curl, CURLOPT_SOCKOPTFUNCTION, socket_is_connected);
    }

    std::string explain(CURL* curl, int result) {
        const auto after = [curl](CURLINFO what) {
            curl_off_t time = 0;
            curl_easy_getinfo(curl, what, &time);
            return std::to_string(time / 1000);
        };
        return std::string(curl_easy_strerror(static_cast<CURLcode>(result))) + " (name after " +
               after(CURLINFO_NAMELOOKUP_TIME_T) + " ms, connected " + after(CURLINFO_CONNECT_TIME_T) + ", secured " +
               after(CURLINFO_APPCONNECT_TIME_T) + ")" +
               (result == CURLE_PEER_FAILED_VERIFICATION ? " (is the console's date right?)" : "");
    }

    int receive_room() {
        return room;
    }

    void game_closes() {
        Clock::rep none = 0;
        closing_since.compare_exchange_strong(none, Clock::now().time_since_epoch().count());
    }

    Clock::duration closing_for() {
        const Clock::rep since = closing_since;
        return since == 0 ? Clock::duration::zero()
                          : Clock::now() - Clock::time_point(Clock::duration(since)) + Clock::duration(1);
    }

} // namespace http_connection
