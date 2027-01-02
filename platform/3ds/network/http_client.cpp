#include "http_client.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <ctime>
#include <curl/curl.h>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <spdlog/spdlog.h>
#include <string_view>
#include <thread>

#include "http_connection.h"
#include "http_pieces.h"
#include "sockets.h"

namespace http_client {

    namespace {

        constexpr size_t BODY_LIMIT = 8 * 1024 * 1024;
        constexpr auto CLOCK_PATIENCE = std::chrono::seconds(3); // of the main thread
        constexpr auto CLOCK_PATIENCE_ELSEWHERE = std::chrono::seconds(15);
        constexpr auto KEEP_PIECES = std::chrono::seconds(60);

        struct Job {
            Request request;
            std::promise<Answer> promise;
            std::atomic<bool> abandoned{false};
            HttpPieces::File file;
            std::ostream* out = nullptr;
            std::stop_token stop;
        };

        const std::thread::id main_thread = std::this_thread::get_id(); // static initialisation runs there

        // Never taken apart: a thread that stop() had to leave behind may still look at it while the program ends.
        struct Shared {
            std::mutex mutex;
            std::condition_variable wake;
            std::deque<std::shared_ptr<Job>> jobs; // under mutex, as are the next four
            std::thread worker;
            bool closed = false;
            bool worker_ended = false;
            std::shared_future<Answer> clock_answer;
            std::atomic<bool> stopping{false};
            std::atomic<int64_t> to_utc{0};
            std::atomic<bool> clock_known{false};
        };
        Shared& shared = *new Shared;

        // The name lookup, the connection and TLS alone can take two seconds.
        long allowed_ms(int asked) {
            return asked <= 0 ? 30000L : std::min<long>(asked * 4L, std::max<long>(asked, 30000L));
        }

        size_t take_body(const char* data, size_t size, size_t count, void* into) {
            auto& body = *static_cast<std::string*>(into);
            const size_t bytes = size * count;
            if (body.size() + bytes > BODY_LIMIT) {
                return 0;
            }
            try {
                body.append(data, bytes);
            } catch (const std::bad_alloc&) {
                return 0;
            }
            return bytes;
        }

        size_t take_header(const char* data, size_t size, size_t count, void*) {
            const size_t bytes = size * count;
            const std::string_view line(data, bytes);
            if (line.size() > 5 && curl_strnequal(data, "date:", 5)) {
                char date[64]{}; // no string: nothing may be thrown through curl
                line.copy(date, sizeof(date) - 1, 5);
                if (const time_t server = curl_getdate(date, nullptr); server > 0) {
                    const int64_t difference = static_cast<int64_t>(server) - static_cast<int64_t>(std::time(nullptr));
                    if (!shared.clock_known.exchange(true)) {
                        spdlog::info("Online: the clock is {} s from UTC", -difference);
                    }
                    shared.to_utc = difference;
                }
            }
            return bytes;
        }

        int has_to_end(void* job, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
            const auto& asked = *static_cast<const Job*>(job);
            return shared.stopping || asked.abandoned || asked.stop.stop_requested() ||
                   (http_connection::closing() &&
                    (!asked.request.post || http_connection::closing_for() > http_connection::LAST_WORDS));
        }

        Answer perform(CURL* curl, Job& job) {
            const Request& request = job.request;
            Answer answer;
            curl_easy_reset(curl); // keeps the connection, the TLS session and the looked-up names
            http_connection::set_up(curl);
            curl_easy_setopt(curl, CURLOPT_URL, request.url.c_str());
            curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
            curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, allowed_ms(request.timeout_ms));
            if (request.stall_s > 0) {
                curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 100L);
                curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, static_cast<long>(request.stall_s));
            }
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, take_body);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, &answer.body);
            curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, take_header);
            curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, has_to_end);
            curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &job);
            curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
            if (request.post) {
                curl_easy_setopt(curl, CURLOPT_POST, 1L);
                curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(request.body.size()));
                curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request.body.c_str());
            }
            curl_slist* headers = nullptr;
            for (const auto& [name, value] : request.headers) {
                headers = curl_slist_append(headers, (name + ": " + value).c_str());
            }
            curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);

            const CURLcode result = curl_easy_perform(curl);
            if (result == CURLE_OK) {
                long status = 0;
                curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
                answer.status = static_cast<int>(status);
            } else {
                answer = {0, {}, http_connection::explain(curl, result)};
            }
            curl_slist_free_all(headers);
            return answer;
        }

        int64_t milliseconds_since(std::chrono::steady_clock::time_point began) {
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began)
                .count();
        }

        void log_request(const Job& job, const Answer& answer, std::chrono::steady_clock::time_point began) {
            // Without what follows the '?': an access code is all it takes to be that player.
            const std::string path = job.request.url.substr(0, job.request.url.find('?'));
            const int64_t took = milliseconds_since(began);
            if (answer.status == 0) {
                spdlog::warn("Online: {} got no answer after {} ms: {}", path, took, answer.error);
            } else {
                spdlog::info("Online: {} HTTP {}, {} bytes, {} ms", path, answer.status, answer.body.size(), took);
            }
        }

        Answer fetch(HttpPieces& pieces, Job& job) {
            const auto began = std::chrono::steady_clock::now();
            HttpPieces::Result result =
                pieces.fetch(job.file, *job.out, [&] { return has_to_end(&job, 0, 0, 0, 0) == 0; });
            const std::string path = job.file.url.substr(0, job.file.url.find('?'));
            const int64_t took = milliseconds_since(began);
            if (result.status == 200) {
                spdlog::info("Online: {}, {} bytes, {} ms: {} kB/s, {} connection(s), receive buffer {} kB", path,
                             result.bytes, took, static_cast<int64_t>(result.bytes) / std::max<int64_t>(took, 1),
                             result.lanes, http_connection::receive_room() / 1024);
            } else {
                spdlog::warn("Online: {} broke off after {} ms and {} bytes: {}", path, took, result.bytes,
                             result.error);
            }
            return {result.status, {}, std::move(result.error)};
        }

        class Worker {
        public:
            ~Worker() {
                pieces.reset();
                if (curl != nullptr) {
                    curl_easy_cleanup(curl);
                }
                if (has_sockets) {
                    sockets::release();
                }
            }

            Answer handle(Job& job) {
                if (has_to_end(&job, 0, 0, 0, 0) != 0) {
                    return {0, {}, "given up"};
                }
                if (!has_sockets && !(has_sockets = sockets::acquire())) {
                    return {0, {}, "no network"};
                }
                if (job.out != nullptr) {
                    return fetch(pieces ? *pieces : pieces.emplace(), job);
                }
                if (curl == nullptr && (curl = http_connection::open()) == nullptr) {
                    return {0, {}, "no memory"};
                }
                const auto began = std::chrono::steady_clock::now();
                Answer answer = perform(curl, job);
                log_request(job, answer, began);
                return answer;
            }

            bool has_pieces() const { return pieces.has_value(); }
            void drop_pieces() { pieces.reset(); }

        private:
            bool has_sockets = false;
            CURL* curl = nullptr;
            std::optional<HttpPieces> pieces;
        };

        std::shared_ptr<Job> next_job(bool wait_forever) {
            std::unique_lock lock(shared.mutex);
            const auto something = [] { return shared.stopping || !shared.jobs.empty(); };
            if (wait_forever) {
                shared.wake.wait(lock, something);
            } else if (!shared.wake.wait_for(lock, KEEP_PIECES, something)) {
                return nullptr;
            }
            if (shared.stopping) {
                return nullptr;
            }
            std::shared_ptr<Job> job = std::move(shared.jobs.front());
            shared.jobs.pop_front();
            return job;
        }

        void work() {
            {
                Worker worker;
                while (!shared.stopping) {
                    const std::shared_ptr<Job> job = next_job(!worker.has_pieces());
                    if (job == nullptr) {
                        worker.drop_pieces();
                        continue;
                    }
                    Answer answer;
                    try {
                        answer = worker.handle(*job);
                    } catch (const std::exception& error) { // no memory: the game goes on without this answer
                        answer = {0, {}, error.what()};
                    }
                    job->promise.set_value(std::move(answer));
                }
            }
            std::scoped_lock lock(shared.mutex);
            shared.worker_ended = true;
            shared.wake.notify_all();
        }

        std::future<Answer> enqueue(const std::shared_ptr<Job>& job, bool first) {
            std::future<Answer> future = job->promise.get_future();
            std::scoped_lock lock(shared.mutex);
            if (!shared.closed && !shared.worker.joinable()) {
                try {
                    shared.worker = std::thread(work);
                } catch (const std::system_error& error) {
                    spdlog::warn("Online: no thread: {}", error.what());
                }
            }
            if (shared.closed || !shared.worker.joinable()) {
                job->promise.set_value({0, {}, "no network"});
                return future;
            }
            shared.jobs.insert(first ? shared.jobs.begin() : shared.jobs.end(), job);
            shared.wake.notify_all();
            return future;
        }

    } // namespace

    std::future<Answer> send(Request request) {
        const auto job = std::make_shared<Job>();
        job->request = std::move(request);
        return enqueue(job, false);
    }

    Answer ask(Request request) {
        const auto job = std::make_shared<Job>();
        const auto patience = std::chrono::milliseconds(request.timeout_ms);
        job->request = std::move(request);
        std::future<Answer> future = enqueue(job, true);
        if (std::this_thread::get_id() == main_thread && future.wait_for(patience) != std::future_status::ready) {
            job->abandoned = true;
            return {0, {}, "no answer in time"};
        }
        return future.get();
    }

    std::future<Answer> start_download(Download what, std::ostream& out, std::stop_token stop) {
        const auto job = std::make_shared<Job>();
        job->file = {.url = std::move(what.url), .from = what.from, .size = what.size};
        job->out = &out;
        job->stop = std::move(stop);
        return enqueue(job, false);
    }

    bool download(const std::string& url, std::ofstream& out, const std::stop_token& stop) {
        return start_download({.url = url}, out, stop).get().status == 200 && out;
    }

    void prepare(const std::string& url) {
        {
            std::scoped_lock lock(shared.mutex);
            if (shared.clock_known || (shared.clock_answer.valid() && shared.clock_answer.wait_for(std::chrono::seconds(
                                                                          0)) != std::future_status::ready)) {
                return;
            }
        }
        std::shared_future<Answer> answer = send({.url = url, .timeout_ms = 5000}).share();
        std::scoped_lock lock(shared.mutex);
        shared.clock_answer = std::move(answer);
    }

    int64_t clock_to_utc() {
        if (!shared.clock_known) {
            std::shared_future<Answer> answer;
            {
                std::scoped_lock lock(shared.mutex);
                answer = shared.clock_answer;
            }
            const bool main = std::this_thread::get_id() == main_thread;
            if (answer.valid()) {
                answer.wait_for(main ? CLOCK_PATIENCE : CLOCK_PATIENCE_ELSEWHERE);
            }
            if (std::scoped_lock lock(shared.mutex); main && !shared.clock_known) {
                shared.clock_answer = {};
            }
        }
        return shared.to_utc;
    }

    void stop() {
        std::unique_lock lock(shared.mutex);
        shared.closed = true;
        shared.stopping = true;
        for (const auto& job : shared.jobs) {
            job->promise.set_value({0, {}, "closing"});
        }
        shared.jobs.clear();
        shared.wake.notify_all();
        if (!shared.worker.joinable()) {
            return;
        }
        // A name lookup or connection that gets no answer cannot be interrupted; the program then ends without it.
        if (shared.wake.wait_for(lock, std::chrono::seconds(1), [] { return shared.worker_ended; })) {
            lock.unlock();
            shared.worker.join();
        } else {
            shared.worker.detach();
        }
    }

} // namespace http_client
