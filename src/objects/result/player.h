#pragma once

#include "../../libs/file/script.h"
#include "../../libs/global_data.h"
#include "../enums.h"
#include "../global/chara_3d.h"
#include "../global/nameplate.h"
#include "score_animator.h"

enum CrownType {
    CROWN_CLEAR = 0,
    CROWN_FC = 1,
    CROWN_DFC = 2
};

class ResultPlayer : public LuaScript {
    sol::protected_function fn_update, fn_draw, fn_draw_gauge, fn_draw_front, fn_chara_pos, fn_chara_mirror,
        fn_nameplate_pos, fn_draw_song_info;
    PlayerNum player_num = PlayerNum::P1;
    bool is_2p = false;
    Nameplate nameplate;
    std::unique_ptr<Chara3D> chara;
    std::optional<double> score_delay;
    int update_index = 0;
    std::vector<std::tuple<std::string, int>> update_list;
    std::string score, good, ok, bad, max_combo, total_drumroll;
    std::optional<ScoreAnimator> score_animator;
    bool high_score_sound_played = false;
    bool chara_revealed = false;
    bool count_up_instant = false;
    double rows_done_ms = 0;
    double count_up_row_ms = 416.667;
    double count_up_score_ms = 833.333;
    std::string count_up_row_sound = "num_up";
    std::string count_up_score_sound = "don";
    bool count_up_sound_1p_only = false;
    void assign_field(const std::string& field_name, const std::string& value);
    void update_score_animation(double current_ms, bool is_skipped);
    void update_ranking();
    std::string ranking_name;
    bool ranking_pending = false;
    void update_medals();
    int medal_serial = 0;

public:
    ResultPlayer() = default;
    // profile: a player who isn't on this machine
    ResultPlayer(PlayerNum player_num, bool has_2p, bool is_2p, const PlayerData* profile = nullptr);
    void update(double current_ms, bool fade_in_finished, bool is_skipped);
    void draw();
    void draw_song_info(const std::string& title, const std::string& subtitle, int song_number);
    double reveal_end_ms();
    void hide_stage();
};
