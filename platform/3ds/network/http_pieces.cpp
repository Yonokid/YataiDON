#include "http_pieces.h"

#include <algorithm>
#include <charconv>
#include <curl/curl.h>
#include <new>
#include <string_view>

#include "http_connection.h"

namespace {
    using Clock = std::chrono::steady_clock;

    constexpr int TRIES = 3;
    constexpr size_t AHEAD = HttpPieces::LANES + 2; // pieces in memory, the one to write next among them
} // namespace

HttpPieces::~HttpPieces() {
    for (Lane& lane : lanes) {
        if (lane.curl != nullptr) {
            curl_easy_cleanup(lane.curl);
        }
    }
    if (multi != nullptr) {
        curl_multi_cleanup(multi);
    }
}

size_t HttpPieces::pieces() const {
    return total == 0 ? 1 : static_cast<size_t>((total - file->from + PIECE - 1) / PIECE);
}

size_t HttpPieces::size_of(size_t index) const {
    return static_cast<size_t>(std::min<uint64_t>(PIECE, total - file->from - static_cast<uint64_t>(index) * PIECE));
}

// Content-Range: bytes 0-131071/4334169
size_t HttpPieces::take_header(const char* data, size_t size, size_t count, void* into) {
    constexpr std::string_view NAME = "content-range: bytes ";
    const std::string_view line(data, size * count);
    if (line.size() > NAME.size() && curl_strnequal(data, NAME.data(), NAME.size())) {
        Lane& lane = *static_cast<Lane*>(into);
        const char* const end = line.data() + line.size();
        std::from_chars(line.data() + NAME.size(), end, lane.first);
        if (const size_t slash = line.rfind('/'); slash != std::string_view::npos) {
            std::from_chars(line.data() + slash + 1, end, lane.total);
        }
    }
    return line.size();
}

size_t HttpPieces::take_body(const char* data, size_t size, size_t count, void* into) {
    Lane& lane = *static_cast<Lane*>(into);
    HttpPieces& owner = *lane.owner;
    const size_t bytes = size * count;
    long status = 0;
    curl_easy_getinfo(lane.curl, CURLINFO_RESPONSE_CODE, &status);
    if (status == 200 && owner.total == 0 && lane.index == 0) {
        if (!owner.in_one) {
            owner.in_one = true;
            curl_off_t length = -1;
            curl_easy_getinfo(lane.curl, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &length);
            if (owner.file->size != nullptr && length > 0) {
                *owner.file->size = static_cast<uint64_t>(length);
            }
        }
        const size_t skip =
            static_cast<size_t>(std::min<uint64_t>(bytes, owner.file->from - std::min(owner.file->from, owner.passed)));
        owner.passed += bytes;
        owner.result.bytes += bytes - skip;
        return skip == bytes || owner.out->write(data + skip, static_cast<std::streamsize>(bytes - skip)) ? bytes : 0;
    }
    if (status != 206 || lane.body.size() + bytes > PIECE) {
        return 0;
    }
    try {
        lane.body.append(data, bytes);
    } catch (const std::bad_alloc&) {
        return 0;
    }
    return bytes;
}

bool HttpPieces::start(Lane& lane, size_t index) {
    if (lane.curl == nullptr && (lane.curl = http_connection::open()) == nullptr) {
        return false;
    }
    lane.owner = this;
    lane.index = index;
    lane.first = lane.total = 0;
    lane.body.clear();
    try {
        lane.body.reserve(total != 0 ? size_of(index) : PIECE);
    } catch (const std::bad_alloc&) {
        return false;
    }
    CURL* const curl = lane.curl;
    curl_easy_reset(curl); // keeps the connection, the TLS session and the looked-up names
    http_connection::set_up(curl);
    curl_easy_setopt(curl, CURLOPT_URL, (address.empty() ? file->url : address).c_str());
    // A download link may lead to another server, as GitHub's do. That is found out once, with the first piece.
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, file->url.starts_with("https:") ? "https" : "http,https");
    const uint64_t first = file->from + static_cast<uint64_t>(index) * PIECE;
    curl_easy_setopt(curl, CURLOPT_RANGE, (std::to_string(first) + "-" + std::to_string(first + PIECE - 1)).c_str());
    curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, 32L * 1024);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 100L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, http_connection::FILE_STALL_S);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, take_header);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &lane);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, take_body);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &lane);
    curl_easy_setopt(curl, CURLOPT_PRIVATE, &lane);
    lane.busy = curl_multi_add_handle(multi, curl) == CURLM_OK;
    lane.used |= lane.busy;
    return lane.busy;
}

void HttpPieces::piece_failed(size_t index, int status, std::string why) {
    const int times = ++failed[index];
    if (times < TRIES) {
        again.push_back(index);
        if (status != 0) { // too many at once, or a server that restarts
            not_before = Clock::now() + std::chrono::seconds(times);
        }
        return;
    }
    result.status = status;
    result.error = std::move(why);
    over = true;
}

void HttpPieces::ended(Lane& lane, int code) {
    long answered = 0;
    curl_easy_getinfo(lane.curl, CURLINFO_RESPONSE_CODE, &answered);
    const int status = static_cast<int>(answered);
    std::string body = std::move(lane.body);
    lane.body = {};
    lane.busy = false;
    if (over) {
        return;
    }
    if (in_one) {
        over = true;
        if (code == CURLE_OK && passed >= file->from) {
            result.status = 200;
        } else {
            result.error = code == CURLE_OK ? "the file is shorter" : http_connection::explain(lane.curl, code);
        }
    } else if (status == 206 && lane.total != 0 && code == CURLE_OK) {
        if (total == 0 && lane.total > file->from) {
            total = lane.total;
            if (file->size != nullptr) {
                *file->size = total;
            }
            const char* there = nullptr;
            curl_easy_getinfo(lane.curl, CURLINFO_EFFECTIVE_URL, &there);
            address = there != nullptr ? there : "";
        }
        if (lane.total != total || lane.first != file->from + static_cast<uint64_t>(lane.index) * PIECE) {
            result.error = "the file changed meanwhile";
            over = true;
        } else if (body.size() == size_of(lane.index)) {
            ready[lane.index] = std::move(body);
        } else {
            piece_failed(lane.index, 0, "a piece came incomplete");
        }
    } else if (status == 429 || status >= 500) {
        piece_failed(lane.index, status, "HTTP " + std::to_string(status));
    } else if (status == 200 && code == CURLE_OK && total == 0) { // an empty file: take_body was never called
        result.status = file->from == 0 ? 200 : 0;
        over = true;
    } else if (status != 0 && status != 206) {
        // A 200 for a later piece is no piece. Nobody may take what there is for the whole file.
        result.status = status == 200 ? 0 : status;
        result.error = "HTTP " + std::to_string(status);
        over = true;
    } else if (code == CURLE_COULDNT_CONNECT && std::ranges::none_of(lanes, &Lane::busy)) {
        result.error =
            http_connection::explain(lane.curl, code); // each try may stand for long, and holds up the game's end
        over = true;
    } else {
        piece_failed(lane.index, 0, http_connection::explain(lane.curl, code));
    }
}

void HttpPieces::write_ready() {
    for (auto piece = ready.find(written); !over && piece != ready.end(); piece = ready.find(written)) {
        if (!out->write(piece->second.data(), static_cast<std::streamsize>(piece->second.size()))) {
            result.error = "could not write";
            over = true;
            return;
        }
        result.bytes += piece->second.size();
        ready.erase(piece);
        if (++written == pieces()) {
            result.status = 200;
            over = true;
        }
    }
}

bool HttpPieces::more_to_start() const {
    // Until the first answer is there nobody knows whether there is a second piece.
    const bool fresh = next == 0 || (total != 0 && next < pieces() && next < written + AHEAD);
    return (fresh || !again.empty()) && Clock::now() >= not_before;
}

HttpPieces::Result HttpPieces::fetch(const File& wanted, std::ostream& to, const std::function<bool()>& go_on) {
    if (multi == nullptr) {
        multi = curl_multi_init();
        if (multi == nullptr) {
            return {.error = "no memory"};
        }
        curl_multi_setopt(multi, CURLMOPT_MAXCONNECTS, static_cast<long>(LANES));
    }
    file = &wanted;
    out = &to;
    result = {};
    address.clear();
    total = passed = 0;
    next = written = 0;
    ready.clear();
    failed.clear();
    again.clear();
    not_before = {};
    in_one = over = false;
    for (Lane& lane : lanes) {
        lane.used = false;
    }

    while (!over) {
        if (!go_on()) {
            result.error = "given up";
            break;
        }
        // One at a time: making a connection stands still until it is made, and `go_on` is asked in between.
        bool refused = false;
        const auto free = std::ranges::find(lanes, false, &Lane::busy);
        if (free != lanes.end() && more_to_start()) {
            const bool repeat = !again.empty();
            const size_t index = repeat ? again.back() : next;
            if (start(*free, index)) {
                repeat ? again.pop_back() : void(next++);
            } else if (refused = true; std::ranges::none_of(lanes, &Lane::busy)) { // fewer at once will do
                result.error = "no memory";
                break;
            }
        }
        int running = 0;
        curl_multi_perform(multi, &running);
        int left = 0;
        bool some_ended = false;
        while (const CURLMsg* message = curl_multi_info_read(multi, &left)) {
            if (message->msg == CURLMSG_DONE) {
                const CURLcode code = message->data.result; // the message is gone with the handle
                Lane* lane = nullptr;
                curl_easy_getinfo(message->easy_handle, CURLINFO_PRIVATE, &lane);
                curl_multi_remove_handle(multi, lane->curl);
                ended(*lane, code);
                some_ended = true;
            }
        }
        write_ready();
        const bool can_start =
            !refused && more_to_start() && std::ranges::any_of(lanes, std::logical_not{}, &Lane::busy);
        if (!over && !some_ended && !can_start) {
            curl_multi_poll(multi, nullptr, 0, 100, nullptr);
        }
    }
    for (Lane& lane : lanes) {
        if (lane.busy) {
            curl_multi_remove_handle(multi, lane.curl);
            lane.busy = false;
        }
        lane.body = {};
        result.lanes += lane.used;
    }
    ready.clear();
    return std::move(result);
}
