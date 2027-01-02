#include "background.h"

#include "../../libs/audio/audio.h"
#include "../../libs/file/script.h"
#include "../../libs/gfx/camera_utils.h"
#include "../../libs/gfx/texture.h"
#include "../../platform/platform.h"

Background::Background(PlayerNum player_num, float bpm, const std::string& scene_preset)
    : interval(std::max(1, platform_traits().background_interval)) {
    if (!script_manager.lua) {
        spdlog::error("Background: Lua state is not available");
        return;
    }
    sol::state& lua = *script_manager.lua;

    if (!lua["Background"].valid()) {
        if (!script_manager.has_lua_script("background")) {
            spdlog::error("No background script in this skin or its parent");
            return;
        }
        std::string script_path = script_manager.get_lua_script_path("background");
        auto result = lua.script_file(script_path, sol::script_pass_on_error);
        if (!result.valid()) {
            sol::error err = result;
            spdlog::error("Error loading background.lua: {}", err.what());
            return;
        }
    }

    sol::object bg_obj = lua["Background"];
    if (!bg_obj.is<sol::table>()) {
        spdlog::error("background.lua did not define a Background table");
        return;
    }
    sol::table background_class = bg_obj;
    sol::protected_function new_func = background_class["new"];

    auto call_result = new_func(static_cast<int>(player_num), bpm, scene_preset);
    if (!call_result.valid()) {
        sol::error err = call_result;
        spdlog::error("Error calling Background.new: {}", err.what());
    } else if (call_result.get_type() != sol::type::table) {
        spdlog::error("Background.new did not return a table");
    } else {
        lua_object = call_result;
        fn_update = lua_object["update"];
        fn_handle_good = lua_object["handle_good"];
        fn_handle_ok = lua_object["handle_ok"];
        fn_handle_bad = lua_object["handle_bad"];
        fn_handle_drumroll = lua_object["handle_drumroll"];
        fn_handle_balloon = lua_object["handle_balloon"];
        fn_handle_kusudama = lua_object["handle_kusudama"];
        fn_handle_gauge = lua_object["handle_gauge"];
        fn_handle_song_end = lua_object["handle_song_end"];
        fn_handle_dan = lua_object["handle_dan"];
        fn_handle_skip = lua_object["handle_skip"];
        fn_handle_score = lua_object["handle_score"];
        fn_handle_ending = lua_object["handle_ending"];
        fn_draw_ending = lua_object["draw_ending"];
        fn_draw_back = lua_object["draw_back"];
        fn_draw_fore = lua_object["draw_fore"];
        fn_draw_gauge = lua_object["draw_gauge"];
        fn_handle_balloon_end = lua_object["handle_balloon_end"];
        fn_handle_gogo = lua_object["handle_gogo"];
        fn_handle_miss_streak = lua_object["handle_miss_streak"];
    }
}

Background::~Background() {
    if (cache) {
        unload_render_texture(*cache);
    }
    if (!lua_object.valid() || !script_manager.lua) {
        return;
    }
    sol::optional<sol::protected_function> destroy = lua_object["destroy"];
    if (destroy) {
        auto result = destroy.value()(lua_object);
        if (!result.valid()) {
            sol::error err = result;
            spdlog::error("Error calling destroy: {}", err.what());
        }
    }
}

void Background::update(double current_ms, float bpm) {
    if (!fn_update.valid()) {
        return;
    }
    PROFILE_SCOPE_N("lua");
    PROFILE_ZONE_NAME(std::string_view("Background:update"));
    if (interval > 1) {
        const unsigned phase = frame++ % static_cast<unsigned>(interval);
        if (phase == static_cast<unsigned>(interval) - 1) {
            redraw = true;
        }
        if (phase != 0) {
            return;
        }
    }
    auto result = fn_update(lua_object, current_ms, bpm);
    if (!result.valid()) {
        sol::error err = result;
        spdlog::error("Error calling update: {}", err.what());
    }
}

void Background::handle_good(PlayerNum player_num) {
    PlayerSoundScope audio_owner(player_num);
    if (!fn_handle_good.valid()) {
        return;
    }
    auto result = fn_handle_good(lua_object, static_cast<int>(player_num));
    if (!result.valid()) {
        sol::error err = result;
        spdlog::error("Error calling handle_good: {}", err.what());
    }
}

void Background::handle_ok(PlayerNum player_num) {
    PlayerSoundScope audio_owner(player_num);
    if (!fn_handle_ok.valid()) {
        return;
    }
    auto result = fn_handle_ok(lua_object, static_cast<int>(player_num));
    if (!result.valid()) {
        sol::error err = result;
        spdlog::error("Error calling handle_ok: {}", err.what());
    }
}

void Background::handle_bad(PlayerNum player_num) {
    PlayerSoundScope audio_owner(player_num);
    if (!fn_handle_bad.valid()) {
        return;
    }
    auto result = fn_handle_bad(lua_object, static_cast<int>(player_num));
    if (!result.valid()) {
        sol::error err = result;
        spdlog::error("Error calling handle_bad: {}", err.what());
    }
}

void Background::handle_drumroll(PlayerNum player_num) {
    PlayerSoundScope audio_owner(player_num);
    if (!fn_handle_drumroll.valid()) {
        return;
    }
    auto result = fn_handle_drumroll(lua_object, static_cast<int>(player_num));
    if (!result.valid()) {
        sol::error err = result;
        spdlog::error("Error calling handle_drumroll: {}", err.what());
    }
}

void Background::handle_balloon(PlayerNum player_num, int remaining) {
    PlayerSoundScope audio_owner(player_num);
    if (!fn_handle_balloon.valid()) {
        return;
    }
    auto result = fn_handle_balloon(lua_object, static_cast<int>(player_num), remaining);
    if (!result.valid()) {
        sol::error err = result;
        spdlog::error("Error calling handle_balloon: {}", err.what());
    }
}

// A kusudama hit: skins without handle_kusudama get handle_balloon, as before.
void Background::handle_kusudama(PlayerNum player_num) {
    PlayerSoundScope audio_owner(player_num);
    if (!fn_handle_kusudama.valid()) {
        handle_balloon(player_num);
        return;
    }
    auto result = fn_handle_kusudama(lua_object, static_cast<int>(player_num));
    if (!result.valid()) {
        sol::error err = result;
        spdlog::error("Error calling handle_kusudama: {}", err.what());
    }
}

void Background::handle_gauge(PlayerNum player_num, float progress, bool is_clear, bool is_rainbow,
                              float clear_progress, float flash) {
    PlayerSoundScope audio_owner(player_num);
    if (!fn_handle_gauge.valid()) {
        return;
    }
    auto result = fn_handle_gauge(lua_object, static_cast<int>(player_num), progress, is_clear, is_rainbow,
                                  clear_progress, flash);
    if (!result.valid()) {
        sol::error err = result;
        spdlog::error("Error calling handle_gauge: {}", err.what());
    }
}

void Background::handle_song_end(PlayerNum player_num, int good, int ok, int bad, int total_notes) {
    PlayerSoundScope audio_owner(player_num);
    if (!fn_handle_song_end.valid()) {
        return;
    }
    auto result = fn_handle_song_end(lua_object, static_cast<int>(player_num), good, ok, bad, total_notes);
    if (!result.valid()) {
        sol::error err = result;
        spdlog::error("Error calling handle_song_end: {}", err.what());
    }
}

void Background::handle_dan(PlayerNum player_num, const sol::table& state) {
    PlayerSoundScope audio_owner(player_num);
    if (!fn_handle_dan.valid()) {
        return;
    }
    auto result = fn_handle_dan(lua_object, static_cast<int>(player_num), state);
    if (!result.valid()) {
        sol::error err = result;
        spdlog::error("Error calling handle_dan: {}", err.what());
    }
}

void Background::handle_score(PlayerNum player_num, int score) {
    PlayerSoundScope audio_owner(player_num);
    if (!fn_handle_score.valid()) {
        return;
    }
    auto result = fn_handle_score(lua_object, static_cast<int>(player_num), score);
    if (!result.valid()) {
        sol::error err = result;
        spdlog::error("Error calling handle_score: {}", err.what());
    }
}

void Background::handle_ending(PlayerNum player_num, const std::string& kind) {
    PlayerSoundScope audio_owner(player_num);
    if (!fn_handle_ending.valid()) {
        return;
    }
    auto result = fn_handle_ending(lua_object, static_cast<int>(player_num), kind);
    if (!result.valid()) {
        sol::error err = result;
        spdlog::error("Error calling handle_ending: {}", err.what());
    }
}

void Background::draw_ending(PlayerNum player_num) {
    PlayerSoundScope audio_owner(player_num);
    if (!fn_draw_ending.valid()) {
        return;
    }
    auto result = fn_draw_ending(lua_object, static_cast<int>(player_num));
    if (!result.valid()) {
        sol::error err = result;
        spdlog::error("Error calling draw_ending: {}", err.what());
    }
}

void Background::handle_balloon_end(PlayerNum player_num) {
    PlayerSoundScope audio_owner(player_num);
    if (!fn_handle_balloon_end.valid()) {
        return;
    }
    auto result = fn_handle_balloon_end(lua_object, static_cast<int>(player_num));
    if (!result.valid()) {
        sol::error err = result;
        spdlog::error("Error calling handle_balloon_end: {}", err.what());
    }
}

void Background::handle_skip(PlayerNum player_num, const sol::table& state) {
    PlayerSoundScope audio_owner(player_num);
    if (!fn_handle_skip.valid()) {
        return;
    }
    auto result = fn_handle_skip(lua_object, static_cast<int>(player_num), state);
    if (!result.valid()) {
        sol::error err = result;
        spdlog::error("Error calling handle_skip: {}", err.what());
    }
}

void Background::draw_back() {
    if (!fn_draw_back.valid()) {
        return;
    }
    if (interval <= 1) {
        call_draw_back();
        return;
    }
    const int width = get_render_width(), height = get_render_height();
    if (!cache || cache->texture.width != width || cache->texture.height != height) {
        if (cache) {
            unload_render_texture(*cache);
        }
        cache = load_render_texture(width, height);
        redraw = true;
    }
    if (cache->id == 0) {
        cache.reset();
        interval = 1;
        call_draw_back();
        return;
    }
    if (redraw) {
        begin_texture_mode(*cache);
        call_draw_back();
        end_texture_mode();
        redraw = false;
    }
    end_mode_2d();
    const Rect whole{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height)};
    Rect source = whole;
    source.height = -source.height; // a render target's picture is stored bottom up
    draw_texture_pro(cache->texture, source, whole, {0.0f, 0.0f}, 0.0f, Color::WHITE);
    begin_mode_2d(compute_camera2d(tex.screen_width, tex.screen_height));
}

void Background::call_draw_back() {
    PROFILE_SCOPE_N("lua");
    PROFILE_ZONE_NAME(std::string_view("Background:draw_back"));
    auto result = fn_draw_back(lua_object);
    if (!result.valid()) {
        sol::error err = result;
        spdlog::error("Error calling draw_back: {}", err.what());
    }
}

void Background::draw_fore() {
    if (!fn_draw_fore.valid()) {
        return;
    }
    PROFILE_SCOPE_N("lua");
    PROFILE_ZONE_NAME(std::string_view("Background:draw_fore"));
    auto result = fn_draw_fore(lua_object);
    if (!result.valid()) {
        sol::error err = result;
        spdlog::error("Error calling draw_fore: {}", err.what());
    }
}

void Background::draw_gauge(PlayerNum player_num) {
    PlayerSoundScope audio_owner(player_num);
    if (!fn_draw_gauge.valid()) {
        return;
    }
    auto result = fn_draw_gauge(lua_object, static_cast<int>(player_num));
    if (!result.valid()) {
        sol::error err = result;
        spdlog::error("Error calling draw_gauge: {}", err.what());
    }
}

void Background::handle_miss_streak(PlayerNum player_num, bool on) {
    PlayerSoundScope audio_owner(player_num);
    if (!fn_handle_miss_streak.valid()) {
        return;
    }
    auto result = fn_handle_miss_streak(lua_object, static_cast<int>(player_num), on);
    if (!result.valid()) {
        sol::error err = result;
        spdlog::error("Error calling handle_miss_streak: {}", err.what());
    }
}

void Background::handle_gogo(PlayerNum player_num, bool on) {
    PlayerSoundScope audio_owner(player_num);
    if (!fn_handle_gogo.valid()) {
        return;
    }
    auto result = fn_handle_gogo(lua_object, static_cast<int>(player_num), on);
    if (!result.valid()) {
        sol::error err = result;
        spdlog::error("Error calling handle_gogo: {}", err.what());
    }
}
