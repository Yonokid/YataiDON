// Platforms the OS never suspends underneath the game (Windows, Linux, macOS).
#include <chrono>

#include "platform.h"

double platform_game_time_ms() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool platform_is_suspended() {
    return false;
}

void platform_initialize_after_window() {}

void* platform_second_screen(int&, int&) {
    return nullptr;
}

bool platform_hold_second_screen(void* window) {
    return window == nullptr;
}

bool platform_touch_back_button() {
    return false;
}

std::optional<std::filesystem::path> platform_replay_file() {
    return std::nullopt;
}
