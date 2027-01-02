#include "skin_install.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <memory>
#include <ostream>
#include <spdlog/spdlog.h>
#include <streambuf>
#include <vector>

#include "../network/http_client.h"
#include "skin_unpack.h"

namespace {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;

    constexpr int TRIES = 4;

    class Pipe : public std::streambuf {
    public:
        std::string take(const std::future<http_client::Answer>& source) {
            std::unique_lock lock(mutex);
            while (waiting.empty()) {
                lock.unlock(); // whatever it wrote last is here by the time it has ended
                const bool ended = source.wait_for(0s) == std::future_status::ready;
                lock.lock();
                if (waiting.empty() && ended) {
                    return {};
                }
                changed.wait_for(lock, 50ms, [this] { return !waiting.empty(); });
            }
            std::string bytes = std::move(waiting.front());
            waiting.pop_front();
            held -= bytes.size();
            changed.notify_all();
            return bytes;
        }
        void close() {
            std::scoped_lock lock(mutex);
            closed = true;
            changed.notify_all();
        }

    protected:
        std::streamsize xsputn(const char* data, std::streamsize size) override {
            std::unique_lock lock(mutex);
            changed.wait(lock, [this] { return closed || held < LIMIT; });
            if (closed) {
                return 0;
            }
            waiting.emplace_back(data, static_cast<size_t>(size));
            held += static_cast<size_t>(size);
            changed.notify_all();
            return size;
        }
        int_type overflow(int_type letter) override {
            const char byte = traits_type::to_char_type(letter);
            return xsputn(&byte, 1) == 1 ? letter : traits_type::eof();
        }

    private:
        static constexpr size_t LIMIT = 3 * 1024 * 1024;
        std::mutex mutex;
        std::condition_variable changed;
        std::deque<std::string> waiting;
        size_t held = 0;
        bool closed = false;
    };

    void pause(const std::stop_token& stop, std::chrono::milliseconds time) {
        for (const auto until = Clock::now() + time; !stop.stop_requested() && Clock::now() < until;) {
            std::this_thread::sleep_for(50ms);
        }
    }
} // namespace

SkinInstall::SkinInstall(std::string source, std::string folder, int format)
    : source(std::move(source)), folder(std::move(folder)), format(format),
      thread([this](const std::stop_token& stop) { work(stop); }) {}

SkinInstall::Progress SkinInstall::progress() const {
    std::scoped_lock lock(mutex);
    return now;
}

void SkinInstall::at(uint64_t done, uint64_t total) {
    std::scoped_lock lock(mutex);
    const auto time = Clock::now();
    const double seconds = std::chrono::duration<double>(time - rate_since).count();
    if (rate_since == Clock::time_point{} || done < rate_from) {
        rate_from = done;
        rate_since = time;
    } else if (seconds >= 2) {
        const double rate = static_cast<double>(done - rate_from) / seconds;
        now.per_second = now.per_second == 0 ? rate : now.per_second * 0.7 + rate * 0.3;
        rate_from = done;
        rate_since = time;
    }
    now.done = done;
    now.total = total;
}

void SkinInstall::end(std::string error, std::string details) {
    if (error.empty()) {
        spdlog::info("Skin: it is on the card");
    } else {
        spdlog::warn("Skin: {} {}", error, details);
    }
    std::scoped_lock lock(mutex);
    now.error = std::move(error);
    now.details = std::move(details);
    now.ended = true;
}

void SkinInstall::work(const std::stop_token& stop) {
    try {
        SkinUnpacker unpacker(folder, format);
        source.starts_with("http") ? from_network(stop, unpacker) : from_card(stop, unpacker);
    } catch (const std::exception& error) { // no memory, most likely
        end("The skin could not be installed.", error.what());
    }
}

void SkinInstall::from_card(const std::stop_token& stop, SkinUnpacker& to) {
    const std::unique_ptr<std::FILE, int (*)(std::FILE*)> file(std::fopen(source.c_str(), "rb"), std::fclose);
    if (!file || std::fseek(file.get(), 0, SEEK_END) != 0) {
        return end("The skin package on the SD card could not be read.");
    }
    const auto total = static_cast<uint64_t>(std::ftell(file.get()));
    std::setvbuf(file.get(), nullptr, _IONBF, 0);
    std::rewind(file.get());
    std::vector<char> bytes(256 * 1024);
    uint64_t done = 0;
    while (!stop.stop_requested()) {
        at(done, total);
        const size_t got = std::fread(bytes.data(), 1, bytes.size(), file.get());
        if (got == 0) {
            return end("The skin package on the SD card is not complete.");
        }
        done += got;
        switch (to.feed(bytes.data(), got)) {
        case SkinUnpacker::State::MORE:
            break;
        case SkinUnpacker::State::MOVED:
            done = to.next();
            to.begin_again();
            std::fseek(file.get(), static_cast<long>(done), SEEK_SET);
            break;
        case SkinUnpacker::State::DONE:
            return end({});
        case SkinUnpacker::State::FAILED:
            return end(to.error());
        }
    }
}

struct SkinInstall::Step {
    SkinUnpacker::State state = SkinUnpacker::State::MORE;
    http_client::Answer answer;
    bool got_on = false;
};

SkinInstall::Step SkinInstall::fetch(const std::stop_token& stop, const std::string& url, uint64_t from,
                                     const std::function<int(const std::string&, uint64_t)>& take) {
    Step step;
    Pipe pipe;
    std::ostream out(&pipe);
    std::stop_source enough;
    const std::stop_callback passed_on(stop, [&] { enough.request_stop(); });
    std::atomic<uint64_t> size{0};
    std::future<http_client::Answer> coming =
        http_client::start_download({.url = url, .from = from, .size = &size}, out, enough.get_token());
    try {
        while (step.state == SkinUnpacker::State::MORE) {
            const std::string bytes = pipe.take(coming);
            if (bytes.empty()) {
                break;
            }
            {
                std::scoped_lock lock(mutex);
                now.trying_again = false;
            }
            step.state = static_cast<SkinUnpacker::State>(take(bytes, size));
        }
    } catch (...) { // the download still writes into the pipe
        enough.request_stop();
        pipe.close();
        coming.wait();
        throw;
    }
    enough.request_stop();
    pipe.close();
    step.answer = coming.get();
    return step;
}

SkinInstall::Step SkinInstall::fetch_package(const std::stop_token& stop, const std::string& url, SkinUnpacker& to) {
    const uint64_t before = to.next();
    uint64_t done = before;
    Step step = fetch(stop, url, before, [&](const std::string& bytes, uint64_t size) {
        done += bytes.size();
        const SkinUnpacker::State state = to.feed(bytes.data(), bytes.size());
        at(done, size);
        return static_cast<int>(state);
    });
    step.got_on = to.next() > before;
    return step;
}

SkinInstall::Step SkinInstall::fetch_part(const std::stop_token& stop, SkinUnpacker& to) {
    if (to.image_size() == 0) {
        std::string json;
        Step step = fetch(stop, source + "skin.json", 0, [&](const std::string& bytes, uint64_t) {
            json += bytes;
            return static_cast<int>(json.size() > 64 * 1024 ? SkinUnpacker::State::FAILED : SkinUnpacker::State::MORE);
        });
        if (step.answer.status == 200) {
            step.state = to.describe(json);
            step.got_on = true;
        }
        return step;
    }
    const size_t before = to.parts();
    Step step = fetch(stop, source + to.image_name(), 0, [&](const std::string& bytes, uint64_t) {
        const SkinUnpacker::State state = to.feed_image(bytes.data(), bytes.size());
        at(to.image_bytes(), to.image_size());
        return static_cast<int>(state);
    });
    step.got_on = to.parts() > before;
    return step;
}

void SkinInstall::from_network(const std::stop_token& stop, SkinUnpacker& to) {
    const bool folder = source.ends_with('/');
    bool in_parts = false;
    int tries = 0;
    while (!stop.stop_requested()) {
        const Step step =
            in_parts ? fetch_part(stop, to) : fetch_package(stop, folder ? source + "skin.zip" : source, to);
        if (step.state == SkinUnpacker::State::DONE) {
            return end({});
        }
        if (step.state == SkinUnpacker::State::FAILED) {
            return end(to.error().empty() ? "There is no skin package at the download link." : to.error());
        }
        to.begin_again();
        if (step.state == SkinUnpacker::State::MOVED) {
            spdlog::info("Skin: {} parts are on the card already", to.parts());
        }
        if (step.got_on && (step.answer.status == 200 || step.state == SkinUnpacker::State::MOVED)) {
            tries = 0;
            continue;
        }
        const int status = step.answer.status;
        if (status == 404 && folder && !in_parts) {
            in_parts = true;
            continue;
        }
        if (status == 200) {
            return end("The skin package at the download link is not complete.");
        }
        if (status == 404 || status == 410) {
            return end("There is no skin package at the download link.", "HTTP " + std::to_string(status));
        }
        if (stop.stop_requested()) {
            return;
        }
        tries = step.got_on ? 1 : tries + 1;
        spdlog::warn("Skin: broke off ({} {}), try {}", status, step.answer.error, tries);
        if (tries == TRIES) {
            return status != 0
                       ? end("The server does not give out the skin right now.", "HTTP " + std::to_string(status))
                       : end("There is no connection to the server. Is Wi-Fi on?", step.answer.error);
        }
        {
            std::scoped_lock lock(mutex);
            now.trying_again = true;
            now.per_second = 0;
            rate_since = {};
        }
        pause(stop, 2s * tries);
    }
}
