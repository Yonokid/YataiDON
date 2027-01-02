#pragma once

#include <chrono>
#include <cstdint>
#include <future>
#include <initializer_list>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "../../http_client.h"

// The part of cpr that src/libs/network/network.cpp uses, over http_client.h.
namespace cpr {

    struct Url {
        std::string text;
        const std::string& str() const { return text; }
    };

    using Header = std::map<std::string, std::string>;

    struct Timeout {
        int ms = 0;
    };

    struct Pair {
        std::string key;
        std::string value;
        Pair(std::string name, std::string text) : key(std::move(name)), value(std::move(text)) {}
    };

    class Fields {
    public:
        Fields() = default;
        Fields(const std::initializer_list<Pair>& list) : pairs(list) {}
        void Add(const Pair& pair) { pairs.push_back(pair); }

        std::string encoded() const {
            static constexpr char HEX[] = "0123456789ABCDEF";
            std::string out;
            const auto append = [&out](const std::string& text) {
                for (const unsigned char c : text) {
                    if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-' ||
                        c == '.' || c == '_' || c == '~') {
                        out += static_cast<char>(c);
                    } else {
                        out += '%';
                        out += HEX[c >> 4];
                        out += HEX[c & 15];
                    }
                }
            };
            for (const Pair& pair : pairs) {
                if (!out.empty()) {
                    out += '&';
                }
                append(pair.key);
                out += '=';
                append(pair.value);
            }
            return out;
        }

    private:
        std::vector<Pair> pairs;
    };

    class Parameters : public Fields {
    public:
        Parameters() = default;
        Parameters(const std::initializer_list<Pair>& list) : Fields(list) {}
    };

    class Payload : public Fields {
    public:
        Payload(const std::initializer_list<Pair>& list) : Fields(list) {} // no other, or Payload({}) has two meanings
    };

    struct Error {
        std::string message;
    };

    struct Response {
        long status_code = 0;
        std::string text;
        Url url; // without the query, which holds the access code: the game logs it
        Error error;
    };

    namespace detail {

        struct Call {
            http_client::Request request;
            std::string query;

            void add(const Url& url) { request.url = url.text; }
            void add(const Header& header) { request.headers.assign(header.begin(), header.end()); }
            void add(const Parameters& parameters) { query = parameters.encoded(); }
            void add(const Payload& payload) { request.body = payload.encoded(); }
            void add(const Timeout& timeout) { request.timeout_ms = timeout.ms; }
        };

        template<typename... Options>
        http_client::Request request(bool post, const Options&... options) {
            Call call;
            call.request.post = post;
            (call.add(options), ...);
            if (!call.query.empty()) {
                call.request.url += "?" + call.query;
            }
            return std::move(call.request);
        }

        inline Response response(const std::string& url, http_client::Answer answer) {
            return {answer.status, std::move(answer.body), {url.substr(0, url.find('?'))}, {std::move(answer.error)}};
        }

    } // namespace detail

    class AsyncResponse {
    public:
        explicit AsyncResponse(http_client::Request request)
            : url(request.url), answer(http_client::send(std::move(request))) {}

        template<typename Rep, typename Period>
        std::future_status wait_for(const std::chrono::duration<Rep, Period>& time) const {
            return answer.wait_for(time);
        }
        template<typename Clock, typename Duration>
        std::future_status wait_until(const std::chrono::time_point<Clock, Duration>& time) const {
            return answer.wait_until(time);
        }
        Response get() { return detail::response(url, answer.get()); }

    private:
        std::string url;
        std::future<http_client::Answer> answer;
    };

    template<typename... Options>
    AsyncResponse GetAsync(const Options&... options) {
        return AsyncResponse(detail::request(false, options...));
    }

    template<typename... Options>
    AsyncResponse PostAsync(const Options&... options) {
        return AsyncResponse(detail::request(true, options...));
    }

    template<typename... Options>
    Response Get(const Options&... options) {
        http_client::Request request = detail::request(false, options...);
        const std::string url = request.url;
        return detail::response(url, http_client::ask(std::move(request)));
    }

    template<typename... Options>
    Response Post(const Options&... options) {
        http_client::Request request = detail::request(true, options...);
        const std::string url = request.url;
        return detail::response(url, http_client::ask(std::move(request)));
    }

} // namespace cpr
