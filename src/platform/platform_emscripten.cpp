#include "platform_emscripten.h"

#include <SDL3/SDL.h>
#include <chrono>
#include <csignal>
#include <emscripten.h>
#include <spdlog/spdlog.h>
#include <unistd.h>

#include "../libs/gfx.h"
#include "../libs/gfx/sdl_compat.h"
#include "platform.h"

std::filesystem::path platform_get_working_directory() {
    spdlog::info("Emscripten: using virtual FS root as working directory");
    return std::filesystem::path("/");
}

void platform_install_crash_handlers() {
    // Emscripten doesn't have traditional signal handling
    // Errors are caught by JS console/window.onerror
    auto handler = [](int) { _exit(0); };
    std::signal(SIGINT, handler);
    std::signal(SIGTERM, handler);
}

void platform_close_window() {
    close_window();
}

int emscripten_run_main_loop(void (*run_frame)()) {
    // emscripten_set_main_loop never returns
    emscripten_set_main_loop(run_frame, 0, 1);
    return 0;
}

// The wasm heap and WebGL memory are too tight to keep assets between screens.
bool platform_retains_assets() {
    return false;
}

bool platform_threaded_renderer() {
    return false;
}

double platform_game_time_ms() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool platform_is_suspended() {
    return false;
}

void platform_initialize_after_window() {
    SDL_SetWindowFillDocument(main_window(), true);
}

void* platform_second_screen(int&, int&) {
    return nullptr;
}

bool platform_hold_second_screen(void* window) {
    return window == nullptr;
}

bool platform_touch_back_button() {
    return false;
}

bool platform_sync_file(const std::filesystem::path&) {
    return true;
}
