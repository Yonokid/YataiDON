#ifdef YATAIDON_HAS_DISCORD

#include "discord_rpc.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <cstdlib>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#include <cstdint>
#include <cstring>
#include <ctime>
#include <memory>
#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>
#include <spdlog/spdlog.h>

#include "../latest_worker.h"

namespace {

    constexpr const char* CLIENT_ID = "1569122578012971028";

    constexpr int TIMEOUT_MS = 1000;
    constexpr uint32_t MAX_FRAME = 64 * 1024;
    enum Opcode : uint32_t {
        HANDSHAKE = 0,
        FRAME = 1,
        CLOSE = 2,
        PING = 3,
        PONG = 4
    };

    class Pipe {
#ifdef _WIN32
        HANDLE handle = INVALID_HANDLE_VALUE;

    public:
        bool is_open() const { return handle != INVALID_HANDLE_VALUE; }

        bool open() {
            for (int i = 0; i < 10 && !is_open(); i++) {
                const std::string name = R"(\\?\pipe\discord-ipc-)" + std::to_string(i);
                handle = CreateFileA(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            }
            return is_open();
        }

        void close() {
            if (is_open()) {
                CloseHandle(handle);
                handle = INVALID_HANDLE_VALUE;
            }
        }

        static unsigned long pid() { return GetCurrentProcessId(); }

        // 1: data waiting, 0: nothing within the timeout, -1: the other end is gone
        int wait_readable(int timeout_ms) {
            for (int waited = 0;; waited += 10) {
                DWORD available = 0;
                if (!PeekNamedPipe(handle, nullptr, 0, nullptr, &available, nullptr)) {
                    return -1;
                }
                if (available > 0) {
                    return 1;
                }
                if (waited >= timeout_ms) {
                    return 0;
                }
                Sleep(10);
            }
        }

        int read_some(char* data, size_t size) {
            DWORD done = 0;
            return ReadFile(handle, data, static_cast<DWORD>(size), &done, nullptr) ? static_cast<int>(done) : -1;
        }

        bool write_all(const std::string& data) {
            DWORD done = 0;
            return WriteFile(handle, data.data(), static_cast<DWORD>(data.size()), &done, nullptr) &&
                   done == data.size();
        }
#else
        int fd = -1;

        bool connect_to(const std::string& path) {
            sockaddr_un address{};
            address.sun_family = AF_UNIX;
            if (path.size() >= sizeof(address.sun_path)) {
                return false;
            }
            std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
            fd = socket(AF_UNIX, SOCK_STREAM, 0);
            if (fd < 0) {
                return false;
            }
#ifdef SO_NOSIGPIPE
            const int on = 1;
            setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
            if (connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
                close();
                return false;
            }
            return true;
        }

    public:
        bool is_open() const { return fd >= 0; }

        bool open() {
            for (const char* variable : {"XDG_RUNTIME_DIR", "TMPDIR", ""}) {
                const char* dir = *variable ? std::getenv(variable) : "/tmp";
                if (!dir) {
                    continue;
                }
                // plain, Flatpak and Snap installs
                for (const char* sub : {"/", "/app/com.discordapp.Discord/", "/snap.discord/"}) {
                    for (int i = 0; i < 10; i++) {
                        if (connect_to(std::string(dir) + sub + "discord-ipc-" + std::to_string(i))) {
                            return true;
                        }
                    }
                }
            }
            return false;
        }

        void close() {
            if (is_open()) {
                ::close(fd);
                fd = -1;
            }
        }

        static unsigned long pid() { return static_cast<unsigned long>(getpid()); }

        // 1: data waiting (or end of stream), 0: nothing within the timeout, -1: error
        int wait_readable(int timeout_ms) {
            pollfd entry{fd, POLLIN, 0};
            return poll(&entry, 1, timeout_ms);
        }

        int read_some(char* data, size_t size) { return static_cast<int>(recv(fd, data, size, 0)); }

        bool write_all(const std::string& data) {
#ifdef MSG_NOSIGNAL
            constexpr int flags = MSG_NOSIGNAL;
#else
            constexpr int flags = 0;
#endif
            return send(fd, data.data(), data.size(), flags) == static_cast<ssize_t>(data.size());
        }
#endif
        Pipe() = default;
        Pipe(const Pipe&) = delete;
        Pipe& operator=(const Pipe&) = delete;
        ~Pipe() { close(); }
    };

    // Discord takes 2 to 128 characters per line.
    std::string fit_line(std::string text) {
        if (text.size() > 128) {
            size_t end = 128;
            while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) {
                end--; // not in the middle of a UTF-8 sequence
            }
            text.resize(end);
        }
        size_t characters = 0;
        for (char c : text) {
            characters += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
        }
        if (characters == 1) {
            text += "​"; // one-kanji titles
        }
        return text;
    }

    // Owned by the worker thread.
    class Connection {
        Pipe pipe;
        DiscordActivity current;
        std::time_t started = 0;
        bool sent = false;
        int nonce = 0;

        bool write_frame(uint32_t opcode, const std::string& body) {
            const uint32_t header[2] = {opcode, static_cast<uint32_t>(body.size())}; // little endian on every target
            std::string frame(reinterpret_cast<const char*>(header), sizeof(header));
            frame += body;
            return pipe.write_all(frame);
        }

        bool read_exact(char* data, size_t size) {
            while (size > 0) {
                if (pipe.wait_readable(TIMEOUT_MS) <= 0) {
                    return false;
                }
                const int got = pipe.read_some(data, size);
                if (got <= 0) {
                    return false;
                }
                data += got;
                size -= static_cast<size_t>(got);
            }
            return true;
        }

        // Reads one reply; false when the connection is unusable.
        bool read_frame() {
            uint32_t header[2];
            if (!read_exact(reinterpret_cast<char*>(header), sizeof(header)) || header[1] > MAX_FRAME) {
                return false;
            }
            std::string body(header[1], '\0');
            if (!read_exact(body.data(), body.size())) {
                return false;
            }
            if (header[0] == CLOSE || body.contains(R"("evt":"ERROR")")) {
                spdlog::warn("Discord: {}", body);
            }
            if (header[0] == PING) {
                return write_frame(PONG, body);
            }
            return header[0] != CLOSE;
        }

        bool connect() {
            if (!pipe.open()) {
                return false;
            }
            sent = false;
            const std::string hello = std::string(R"({"v":1,"client_id":")") + CLIENT_ID + R"("})";
            if (!write_frame(HANDSHAKE, hello) || !read_frame()) {
                pipe.close();
                return false;
            }
            spdlog::info("Connected to Discord");
            return true;
        }

        std::string payload() {
            rapidjson::StringBuffer buffer;
            rapidjson::Writer<rapidjson::StringBuffer> json(buffer);
            const auto text = [&](const char* key, const std::string& value) {
                if (!value.empty()) {
                    json.Key(key);
                    json.String(value.c_str(), static_cast<rapidjson::SizeType>(value.size()));
                }
            };
            json.StartObject();
            text("cmd", "SET_ACTIVITY");
            text("nonce", std::to_string(++nonce));
            json.Key("args");
            json.StartObject();
            json.Key("pid");
            json.Uint64(Pipe::pid());
            json.Key("activity");
            json.StartObject();
            text("details", fit_line(current.details));
            text("state", fit_line(current.state));
            if (current.timed) {
                json.Key("timestamps");
                json.StartObject();
                json.Key("start");
                json.Int64(started);
                json.EndObject();
            }
            if (!current.url.empty()) { // Discord shows buttons to everyone but yourself
                json.Key("buttons");
                json.StartArray();
                json.StartObject();
                text("label", "View song");
                text("url", current.url);
                json.EndObject();
                json.EndArray();
            }
            json.Key("assets");
            json.StartObject();
            text("large_image", "logo");
            json.EndObject();
            json.EndObject();
            json.EndObject();
            json.EndObject();
            return buffer.GetString();
        }

    public:
        void update(const DiscordActivity& activity) {
            if (activity != current) {
                current = activity;
                started = std::time(nullptr);
                sent = false;
            }
            // drain replies; this is also how a closed Discord is noticed
            while (pipe.is_open()) {
                const int ready = pipe.wait_readable(0);
                if (ready == 0) {
                    break;
                }
                if (ready < 0 || !read_frame()) {
                    pipe.close();
                }
            }
            if (!pipe.is_open() && !connect()) {
                return;
            }
            if (!sent) {
                sent = write_frame(FRAME, payload());
                if (!sent) {
                    pipe.close();
                }
            }
        }
    };

    struct Client {
        Connection connection;
        LatestWorker worker; // destroyed (joined) before the connection it uses
    };

    std::unique_ptr<Client> client;

} // namespace

void discord_update(const DiscordActivity& activity) {
    if (!*CLIENT_ID) {
        return;
    }
    if (!client) {
        client = std::make_unique<Client>();
    }
    client->worker.submit([connection = &client->connection, activity] { connection->update(activity); });
}

void discord_shutdown() {
    client.reset();
}

#endif
