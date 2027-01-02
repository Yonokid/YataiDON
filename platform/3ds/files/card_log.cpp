#include "card_log.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string_view>

namespace {

    char buffer[card_log::BUFFER_BYTES];
    char partial[1024];
    std::mutex buffer_mutex;
    size_t partial_length = 0;
    size_t head = 0; // bytes ever added; the next one goes to head % BUFFER_BYTES
    size_t tail = 0; // bytes ever written out: only write_out() moves it, so what lies between stays put
    size_t lines_lost = 0;
    bool full = false;

    std::mutex file_mutex;
    int file = -1;
    card_log::Write write_file = nullptr;
    std::atomic<bool> writer{false};

    size_t room() {
        return sizeof(buffer) - (head - tail);
    }

    void copy_in(std::string_view text) {
        for (size_t done = 0; done < text.size();) {
            const size_t at = head % sizeof(buffer);
            const size_t count = std::min(text.size() - done, sizeof(buffer) - at);
            std::memcpy(buffer + at, text.data() + done, count);
            head += count;
            done += count;
        }
    }

    void add_line(std::string_view text, bool always) {
        if (full && !always) {
            return;
        }
        char note[48] = "";
        if (lines_lost > 0) {
            std::snprintf(note, sizeof(note), "(%u lines left out here)\n", static_cast<unsigned>(lines_lost));
        }
        const std::string_view before(note);
        if (before.size() + text.size() > room()) {
            lines_lost++;
            return;
        }
        copy_in(before);
        copy_in(text);
        lines_lost = 0;
        if (!full && head >= card_log::FILE_BYTES) {
            full = true;
            constexpr std::string_view LAST = "(the log is full: only critical errors and the end follow)\n";
            copy_in(LAST.substr(0, LAST.size() <= room() ? LAST.size() : 0));
        }
    }

    void make_room() {
        size_t left;
        {
            const std::scoped_lock lock(buffer_mutex);
            left = room();
        }
        if (left < 2048) {
            card_log::write_out();
        }
    }

    void add_stamped(const char* format, va_list args, bool always) {
        char text[512];
        const auto now = std::chrono::system_clock::now();
        const std::time_t seconds = std::chrono::system_clock::to_time_t(now);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
        std::tm local = {};
        localtime_r(&seconds, &local);
        int length = std::snprintf(text, sizeof(text), "[%02d:%02d:%02d.%03d] [3ds] ", local.tm_hour, local.tm_min,
                                   local.tm_sec, static_cast<int>(ms));
        length += std::max(0, std::vsnprintf(text + length, sizeof(text) - static_cast<size_t>(length), format, args));
        const size_t end = std::min<size_t>(static_cast<size_t>(length), sizeof(text) - 2);
        text[end] = '\n';
        if (always) {
            make_room();
        }
        const std::scoped_lock lock(buffer_mutex);
        add_line({text, end + 1}, always);
    }

} // namespace

void card_log::set_file(int opened, Write write) {
    const std::scoped_lock lock(file_mutex);
    file = opened;
    write_file = write;
}

void card_log::has_writer() {
    writer.store(true);
}

void card_log::add(const char* text, size_t length) {
    std::string_view rest(text, length);
    const bool critical = rest.find("[critical]") != std::string_view::npos;
    if (critical) {
        make_room();
    }
    {
        const std::scoped_lock lock(buffer_mutex);
        while (!rest.empty()) {
            const size_t end = rest.find('\n');
            const bool ends = end != std::string_view::npos;
            const std::string_view piece = rest.substr(0, end);
            const size_t count = std::min(piece.size(), sizeof(partial) - 1 - partial_length);
            std::memcpy(partial + partial_length, piece.data(), count);
            partial_length += count;
            if (ends) {
                partial[partial_length] = '\n';
                add_line({partial, partial_length + 1}, critical);
                partial_length = 0;
            }
            rest.remove_prefix(ends ? end + 1 : rest.size());
        }
    }
    if (critical || !writer.load(std::memory_order_relaxed)) {
        write_out();
    }
}

void card_log::line(const char* format, ...) {
    va_list args;
    va_start(args, format);
    add_stamped(format, args, false);
    va_end(args);
}

void card_log::last_line(const char* format, ...) {
    va_list args;
    va_start(args, format);
    add_stamped(format, args, true);
    va_end(args);
}

bool card_log::waiting() {
    const std::scoped_lock lock(buffer_mutex);
    return head != tail;
}

bool card_log::write_out() {
    const std::scoped_lock writing(file_mutex);
    if (file < 0 || write_file == nullptr) {
        return false;
    }
    for (;;) {
        size_t from, count;
        {
            const std::scoped_lock lock(buffer_mutex);
            from = tail % sizeof(buffer);
            count = std::min(head - tail, sizeof(buffer) - from);
        }
        if (count == 0) {
            return true;
        }
        const bool written = write_file(file, buffer + from, count);
        const std::scoped_lock lock(buffer_mutex);
        tail += count; // also what a full or missing card did not take: it would only stand in the way
        if (!written) {
            return false;
        }
    }
}
