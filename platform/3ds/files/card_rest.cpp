#include "card_rest.h"

#include <3ds.h>
#include <atomic>
#include <string>

#include "../../../src/libs/global_data.h"

namespace {
    constexpr u64 LOADING_TICKS = SYSCLOCK_ARM11 / 10;
    constexpr u64 SETTLED_TICKS = 2ULL * SYSCLOCK_ARM11;
    constexpr u64 LEFT_ALONE_TICKS = 15ULL * SYSCLOCK_ARM11;
    constexpr u64 BROWSING_TICKS = 7ULL * SYSCLOCK_ARM11 / 10;
    std::atomic<u64> frame_tick{0}, busy_until{0}, choosing_until{0}, browsing_until{0}, settling_until{0};

    bool rests(u64 until) {
        const u64 frame = frame_tick.load(), tick = svcGetSystemTick();
        return tick >= until && tick <= frame + LOADING_TICKS;
    }
} // namespace

void card_rest::frame(bool buttons) {
    static std::string screen;
    const u64 tick = svcGetSystemTick();
    if (screen != global_data.current_screen || tick - frame_tick.load() > LOADING_TICKS) {
        settling_until.store(tick + SETTLED_TICKS);
    }
    const bool song = screen.contains("GAME") || screen.contains("TUTORIAL");
    if (song || buttons || screen != global_data.current_screen || tick - frame_tick.load() > LOADING_TICKS) {
        busy_until.store(tick + SETTLED_TICKS);
        const bool choosing = global_data.current_screen.contains("SELECT");
        choosing_until.store(tick + (choosing ? LEFT_ALONE_TICKS : SETTLED_TICKS));
        if (choosing && buttons) {
            browsing_until.store(tick + BROWSING_TICKS);
        }
    }
    if (screen != global_data.current_screen) {
        screen = global_data.current_screen;
    }
    frame_tick.store(tick);
}

bool card_rest::now() {
    return rests(busy_until.load());
}

bool card_rest::for_long() {
    return rests(choosing_until.load());
}

bool card_rest::browsing_or_loading() {
    const u64 frame = frame_tick.load(), tick = svcGetSystemTick();
    return tick < browsing_until.load() || tick < settling_until.load() || tick > frame + LOADING_TICKS;
}
