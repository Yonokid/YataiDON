#include "dan_game_lua.h"

#include "../../scenes/game_dan.h"

DanGameLua::DanGameLua(const std::string& title) {
    if (!script_manager.lua) {
        return;
    }
    if (!load("DanGameDraw", "dan_game_draw", title)) {
        return;
    }
    fn_draw = lua_object["draw"];
}

void DanGameLua::draw(const DanInfoCache& cache, const std::vector<bool>& exam_failed, int song_index, int dan_color,
                      int dan_rank, double frame_ms) {
    if (!fn_draw.valid()) {
        return;
    }
    if (!state.valid()) {
        state = script_manager.lua->create_table();
    }
    sol::table& t = state;
    t["song_index"] = song_index;
    t["dan_color"] = dan_color;
    t["dan_rank"] = dan_rank;
    t["frame_ms"] = frame_ms;
    t["remaining_notes"] = cache.remaining_notes;

    sol::table rows = lua_subtable(t, "rows");
    for (size_t i = 0; i < cache.exam_data.size(); i++) {
        const DanExamInfo& d = cache.exam_data[i];
        sol::table r = lua_subtable(rows, i + 1);
        r["exam_type"] = d.exam_type;
        r["exam_range"] = d.exam_range;
        r["red_value"] = d.red_value;
        r["counter_value"] = d.counter_value;
        r["progress"] = d.progress;
        r["bar_width"] = d.bar_width;
        r["bar_texture"] = d.bar_texture;
        r["bar_state"] = d.bar_state;
        r["gothrough"] = d.gothrough;
        r["song_count"] = d.song_count;
        r["failed"] = i < exam_failed.size() && exam_failed[i];
        sol::table ss = lua_subtable(r, "song_state"), sv = lua_subtable(r, "song_value");
        sol::table sp = lua_subtable(r, "song_progress");
        for (size_t j = 0; j < 3; j++) {
            ss[j + 1] = d.song_state[j];
            sv[j + 1] = d.song_value[j];
            sp[j + 1] = d.song_progress[j];
        }
    }
    call(fn_draw, "DanGameLua:draw", t);
}
