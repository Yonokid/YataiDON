// platform.h hooks shared by every build, with per-OS branches where the allocator differs.
#include "../libs/file/config.h"
#include "../libs/gfx.h"
#include "../libs/input/ime_ui.h"
#include "platform.h"
#ifdef YATAIDON_HAS_WINDOW_ICON
#include "../libs/gfx/sdl_compat.h"

extern const unsigned char window_icon_png[];
extern const size_t window_icon_png_size;
#endif
#if defined(__GLIBC__) || defined(__ANDROID__)
#include <malloc.h>
#elif defined(__APPLE__)
#include <malloc/malloc.h>
#endif

void platform_configure_allocator() {
#if defined(__GLIBC__)
    mallopt(M_ARENA_MAX, 2);
    mallopt(M_MMAP_THRESHOLD, 128 * 1024);
    mallopt(M_TRIM_THRESHOLD, 128 * 1024);
#elif defined(__ANDROID__)
#if defined(M_DECAY_TIME)
    mallopt(M_DECAY_TIME, 0); // return unused pages immediately
#endif
#endif
}

void platform_trim_heap() {
#if defined(__GLIBC__)
    malloc_trim(0);
#elif defined(__ANDROID__)
#if defined(M_PURGE_ALL)
    mallopt(M_PURGE_ALL, 0);
#endif
#if defined(M_PURGE)
    mallopt(M_PURGE, 0);
#endif
#elif defined(__APPLE__)
    malloc_zone_pressure_relief(nullptr, 0);
#endif
}

void platform_poll_input() {}

void platform_initialize_animation_worker() {}

bool platform_present_paces_frames() {
    return false;
}

bool platform_always_vsynced() {
#if defined(PLATFORM_ANDROID) || defined(__EMSCRIPTEN__)
    return true;
#else
    return false;
#endif
}

TextureUploadBudget platform_texture_upload_budget() {
    return {SIZE_MAX, 32u << 20, false};
}
bool platform_list_directory(const std::filesystem::path&, std::vector<PlatformFileEntry>&) {
    return false;
}
void platform_begin_file_scan() {}

int platform_run_main(int (*game_main)(int, char**), int argc, char** argv) {
    return game_main(argc, argv);
}

unsigned platform_window_flags(unsigned flags) {
    return flags | window_flag::RESIZABLE;
}

int platform_download_connections() {
    return 16;
}

float platform_supersample() {
    return 2.0f;
}

void platform_init_window() {
    ime_ui_set_hint();
    init_window(1280, 720, "YataiDON");
#ifdef YATAIDON_HAS_WINDOW_ICON
    Image icon = load_image_from_memory({window_icon_png, window_icon_png_size});
    if (SDL_Surface* surface =
            SDL_CreateSurfaceFrom(icon.width, icon.height, SDL_PIXELFORMAT_RGBA32, icon.data, icon.width * 4)) {
        SDL_SetWindowIcon(main_window(), surface);
        SDL_DestroySurface(surface);
    }
    unload_image(icon);
#endif
    ime_ui_install();
}

int platform_apply_target_fps(int fps) {
    return fps;
}

std::unique_ptr<PlatformVideoDecoder> platform_open_video_decoder(const std::filesystem::path&,
                                                                  const std::atomic<bool>&) {
    return nullptr;
}

bool platform_take_text_replacement() {
    return false;
}

bool platform_async_text_build() {
#ifdef __EMSCRIPTEN__
    return false;
#else
    return true;
#endif
}

bool platform_file_stamp(const std::filesystem::path&, int64_t&, int64_t&) {
    return false;
}

bool platform_read_file(const char*, std::vector<unsigned char>&) {
    return false;
}

bool platform_resolve_file_path(const std::filesystem::path&, std::filesystem::path&) {
    return false;
}

bool platform_preload_song_previews() {
    return false;
}

size_t platform_sound_cache_bytes() {
    return 256u << 20;
}

void platform_load_config(Config&, const toml::table&) {}

void platform_save_config(const Config&, toml::table&) {}

void platform_config_defaults(Config& config) {
#if defined(PLATFORM_ANDROID) || defined(YATAIDON_PLATFORM_IOS)
    config.general.touch_input = true;
#endif
#ifdef PLATFORM_ANDROID
    config.audio.buffer_size = 256;
#endif
#ifdef __APPLE__
    config.video.vsync = true;
#endif
}
