// The hooks of platform.h that only the 3DS answers in its own way. Every other platform builds this file.
#include <limits>

#include "../libs/gfx.h"
#include "platform.h"

const PlatformTraits& platform_traits() {
    static constexpr PlatformTraits traits;
    return traits;
}

void platform_collect_input() {}

float platform_text_raster_scale() {
    return 1.0f;
}

Texture platform_load_text_texture(const Image& image, float) {
    return load_texture_from_image(image);
}

Texture platform_load_folder_picture(const std::filesystem::path& file) {
    return load_texture_mipmapped(file.string().c_str());
}

void platform_adjust_label_font(Font&, std::span<const unsigned char>, float, float) {}

SongCacheUse platform_song_cache_use() {
    return SongCacheUse::SCAN;
}

bool platform_hold_background_writes() {
    return false;
}

bool platform_hold_background_work() {
    return false;
}

void platform_prepare_song_preview(const std::filesystem::path&) {}

bool platform_song_preview_ready(const std::filesystem::path&) {
    return true;
}

void platform_player_waits_for_this_thread(bool) {}

void platform_background_thread() {}

void platform_drum_live(PlayerNum, PlayerNum, const std::string&, const std::string&) {}

bool platform_drum_sound_started(PlayerNum, bool) {
    return false;
}

void platform_drum_ready(PlayerNum, const std::string&, const std::string&) {}

bool platform_drum_hit(PlayerNum, bool) {
    return false;
}

double platform_song_lag_ms() {
    return 0.0;
}

bool platform_begin_part(unsigned) {
    return true;
}

bool platform_begin_moving_part(uint32_t, float, float, float) {
    return true;
}

void platform_end_part() {}

void platform_label_rounded(float, float) {}

void platform_label_unfinished() {}

bool platform_character_pose_complete() {
    return true;
}

void platform_finish_character_poses() {}

void platform_read_texture_now(const Texture&) {}

const DrumBindings* platform_pad_bindings(PlayerNum) {
    return nullptr;
}

bool platform_read_draw_params(lua_State*, int, DrawTextureParams&) {
    return false;
}

bool platform_push_lua_record(lua_State*, const void*, std::span<const LuaField>) {
    return false;
}

std::unique_ptr<PlatformCamera> platform_open_camera() {
    return nullptr;
}

void platform_new_threads_are_optional(bool) {}

int64_t platform_clock_to_utc() {
    return 0;
}
