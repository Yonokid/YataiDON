#pragma once

#include <atomic>
#include <cstdint>

// The way to the screen for pictures finished one refresh ahead, so that a single slow frame repeats no picture. The
// pictures are numbered; number n lies in buffer n % 3, and every number passes four marks in this order:
//
//   given  handed to the GPU                                     main thread
//   done   complete in its buffer                                interrupt thread
//   asked  the screen has been asked to show it from the next vblank on     "
//   shown  the screen has taken that request                                "
//
// - A request is made only when none is open, so none is ever replaced: every picture is shown, one a vblank at most.
// - `shown` follows from the screen having no open request, not from counting vblanks: an interrupt that comes late,
//   out of order or not at all delays a picture, but cannot make a buffer look free that is still on the screen.
// - The next picture may be given only while there is room(), that is, once picture given - 1 is on the screen. Its
//   buffer held picture given - 2 before that one, so it is neither on the screen nor asked for.
//
// Screen has `bool pending()`, whether a request is open, and `bool present(void* buffer, unsigned pair)`, which makes
// one and says whether it replaced an open one. `pair` is the pair of address registers to use, 0 or 1 in turn.
template<typename Screen>
class PictureQueue {
public:
    explicit PictureQueue(Screen screen) : screen_(screen) {}

    // While it is not running, no request is open and the GPU copies nothing to a buffer. `on_screen` was shown with
    // `pair`; the other two buffers are free.
    void start(void* on_screen, void* second, void* third, unsigned pair) {
        const uint32_t now = given_.load(std::memory_order_relaxed);
        buffers_[now % 3] = on_screen;
        buffers_[(now + 1) % 3] = second;
        buffers_[(now + 2) % 3] = third;
        pair_ = pair;
        repeats_.store(0, std::memory_order_relaxed);
        running_.store(true, std::memory_order_release);
    }
    // Only while everything given is shown.
    void stop() { running_.store(false, std::memory_order_release); }
    bool running() const { return running_.load(std::memory_order_acquire); }

    bool room() const { return waiting() <= 1; }
    bool all_shown() const { return waiting() == 0; }
    // Where the next picture goes, and that it is on its way there. Only while there is room.
    void* next_buffer() const { return buffers_[(given_.load(std::memory_order_relaxed) + 1) % 3]; }
    void give() { given_.fetch_add(1, std::memory_order_release); }
    // The newest complete picture. It stays as it is until two more have been given.
    void* last_done() const { return buffers_[done_.load(std::memory_order_acquire) % 3]; }

    uint32_t take_repeats() { return repeats_.exchange(0, std::memory_order_relaxed); }

    // The GPU is done with everything given. False if that was known.
    bool gpu_done() {
        const uint32_t given = given_.load(std::memory_order_acquire);
        return done_.exchange(given, std::memory_order_acq_rel) != given;
    }
    void advance() {
        if (screen_.pending()) {
            return;
        }
        uint32_t asked = asked_;
        shown_.store(asked, std::memory_order_release);
        if (asked == done_.load(std::memory_order_acquire)) {
            return;
        }
        asked_ = ++asked;
        pair_ ^= 1;
        screen_.present(buffers_[asked % 3], pair_);
    }
    void vblank() {
        advance();
        const uint32_t shown = shown_.load(std::memory_order_relaxed);
        if (shown == shown_at_vblank_) {
            repeats_.fetch_add(1, std::memory_order_relaxed);
        }
        shown_at_vblank_ = shown;
    }

private:
    uint32_t waiting() const { return given_.load(std::memory_order_relaxed) - shown_.load(std::memory_order_acquire); }

    Screen screen_;
    void* buffers_[3] = {};
    std::atomic<bool> running_{false};
    std::atomic<uint32_t> given_{0}, done_{0}, shown_{0};
    std::atomic<uint32_t> repeats_{0};
    // The interrupt thread's own, but for start().
    uint32_t asked_ = 0, shown_at_vblank_ = 0;
    unsigned pair_ = 0;
};
