#pragma once

#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class OnlineSocket {
public:
    enum class State {
        IDLE,
        CONNECTING,
        OPEN,
        CLOSED
    };

    static bool available();

    ~OnlineSocket() { close(); }

    void connect(const std::string& access_code);
    void send(std::string json);
    std::vector<std::string> receive();
    State state() const { return state_.load(); }
    void close();

private:
    void run(const std::stop_token& stop, const std::string& access_code);

    std::atomic<State> state_{State::IDLE};
    std::mutex mutex;
    std::vector<std::string> outbox;
    std::vector<std::string> inbox;
    std::jthread worker;
};
