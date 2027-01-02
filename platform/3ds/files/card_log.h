#pragma once

#include <cstddef>

// Gathers latest.log's lines in a buffer that a background thread writes when the card is free: a write takes 60 ms to
// over a second, and every read waits behind it. Lines that do not fit are counted and dropped.
namespace card_log {

    inline constexpr size_t BUFFER_BYTES = 16 * 1024;
    inline constexpr size_t FILE_BYTES = 512 * 1024;

    using Write = bool (*)(int file, const char* text, size_t length);

    // -1: it is being closed.
    void set_file(int file, Write write);
    // Until then each add() writes at once.
    void has_writer();

    void add(const char* text, size_t length);
    [[gnu::format(printf, 1, 2)]] void line(const char* format, ...);
    // Also when the file is full.
    [[gnu::format(printf, 1, 2)]] void last_line(const char* format, ...);

    bool write_out();
    bool waiting();

} // namespace card_log
