#include "player.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <map>
#include <numbers>
#include <optional>
#include <random>
#include <ranges>
#include <utility>
#include <vector>

#include "../../libs/audio/audio.h"
#include "../../libs/file/scores.h"
#include "../../libs/gfx/text.h"
#include "../../libs/input/input.h"
#include "../../platform/platform.h"
#include "objects/global/chara_3d.h"

Player::Player(std::optional<SongParser>& parser_ref, PlayerNum player_num_param, int difficulty_param,
               bool is_2p_param, const Modifiers& modifiers_param, std::string score_method_param)
    : JudgeCore(difficulty_param, modifiers_param, score_method_param == ScoreMethod::GEN3, is_2p_param),
      player_num(player_num_param), input_player(player_num_param),
      visual_offset(global_data.config->general.visual_offset), score_method(std::move(score_method_param)),
      parser(parser_ref), course(difficulty_param), combo_display(combo, 0), score_counter(is_2p, player_num) {
    PlayerSoundScope audio_owner(player_num);
    init_player_textures();
    reset_chart();
    don_hitsound = "hitsound_don_" + std::to_string(static_cast<int>(player_num)) + "p";
    kat_hitsound = "hitsound_kat_" + std::to_string(static_cast<int>(player_num)) + "p";

    std::string pnum = std::to_string(static_cast<int>(player_num));
    lane_cover_tex_id = tex.get_texture("lane/" + pnum + "p_lane_cover");
    lane_icon_tex_id = tex.get_texture("lane/" + pnum + "p_icon");
    for (int t = 1; t <= 9; ++t) {
        std::string name = "notes/" + std::to_string(t);
        note_tex_ids[t] = tex.has_texture(name) ? tex.get_texture(name) : nullptr;
    }
    note_tex_ids[static_cast<int>(NoteType::BOMB)] =
        tex.has_texture("notes/bomb") ? tex.get_texture("notes/bomb") : nullptr;

    init_branch_indicator();

    std::string player_id = get_player_id(player_num);
    auto pd = scores_manager.get_player_data(player_id);
    nameplate = Nameplate(pd ? pd->username : "", pd ? pd->title : "", global_data.player_num, pd ? pd->dan : -1,
                          pd ? pd->gold : false, pd ? pd->rainbow : false, pd ? pd->title_bg : 0);
    chara = make_chara_from_player_data(pd ? &*pd : nullptr, false, true);
    chara->puchi_scale = tex.chara_3d_config.game_puchi_scale;
    if (pd) {
        chara->set_don_colors(pd->chara_color_1, pd->chara_color_2, pd->chara_color_3);
        chara->apply_face(pd->chara_face_index);
    } else {
        chara->set_don_colors(chara_default_color_1(player_num), chara_default_color_2(player_num),
                              {249, 240, 225, 255});
    }
    apply_anim(AnimIndex::DON_NORMAL);
    if (global_data.config->general.judge_counter && !is_2p) {
        judge_counter = JudgeCounter();
    }
}

void Player::init_branch_indicator() {
    branch_indicator.reset();
    if (parser.has_value() && !parser->metadata.course_data.empty() &&
        parser->metadata.course_data[course].is_branching) {
        branch_indicator = BranchIndicator();
    }
}

void Player::apply_replay_appearance(const PlayerData& pd) {
    nameplate = Nameplate(pd.username, pd.title, player_num, pd.dan, pd.gold, pd.rainbow, pd.title_bg);
    chara = make_chara_from_player_data(&pd, false, true);
    chara->puchi_scale = tex.chara_3d_config.game_puchi_scale;
    chara->set_don_colors(pd.chara_color_1, pd.chara_color_2, pd.chara_color_3);
    chara->apply_face(pd.chara_face_index);
    apply_anim(AnimIndex::DON_NORMAL);
}

void Player::use_costume(int cos_index) {
    PlayerData pd;
    pd.chara_cos_index = cos_index;
    chara = make_chara_from_player_data(&pd, false, true);
    chara->puchi_scale = tex.chara_3d_config.game_puchi_scale;
    apply_anim(AnimIndex::DON_NORMAL);
}

void Player::draw_lane_course_name(int frame, int index, float y) {
    const SkinInfo* cfg = font_manager.get_text_info("lane_course_name");
    if (!cfg || !t_lane_difficulty || frame < 0 || static_cast<size_t>(frame) >= lane_course_names.size() ||
        !lane_course_names[frame] || static_cast<size_t>(index) >= t_lane_difficulty->x.size() ||
        t_lane_difficulty->x2[index] <= 0.0f) {
        return;
    }
    OutlinedText& name = *lane_course_names[frame];
    name.draw({.x = t_lane_difficulty->x[index] + cfg->x - name.width / 2.0f,
               .y = y + t_lane_difficulty->y[index] + cfg->y - name.height / 2.0f});
}

void Player::init_player_textures() {
    t_lane_background = tex.get_texture("lane/lane_background");
    t_ai_lane_background = tex.get_texture("lane/ai_lane_background");
    t_lane_hit_circle = tex.get_texture("lane/lane_hit_circle");
    t_dan_lane_cover = tex.get_texture("lane/dan_lane_cover");
    t_drum = tex.get_texture("lane/drum");
    t_lane_difficulty = tex.get_texture("lane/lane_difficulty");
    lane_course_names = {};
    if (const SkinInfo* cfg = font_manager.get_text_info("lane_course_name")) {
        for (size_t f = 0; f < lane_course_names.size(); f++) {
            std::string key = "lane_course_name_" + std::to_string(f);
            std::string label = font_manager.get_text_info(key) ? font_manager.get_text_label(key) : "";
            if (!label.empty()) {
                lane_course_names[f] = std::make_unique<OutlinedText>(label, cfg->font_size, Color::WHITE, Color::BLACK,
                                                                      false, cfg->outline >= 0 ? cfg->outline : 3.0f);
            }
        }
    }
    t_timer = tex.get_texture("lane/timer");
    t_auto_icon = tex.get_texture("lane/auto_icon_" + global_data.config->general.language);
    t_lane_score_cover = tex.get_texture("lane/lane_score_cover");
    t_mod_shinuchi = tex.has_texture("lane/mod_shinuchi") ? tex.get_texture("lane/mod_shinuchi") : nullptr;

    t_notes_0 = tex.get_texture("notes/0");
    t_notes_8 = tex.get_texture("notes/8");
    t_notes_9 = tex.get_texture("notes/9");
    t_notes_10 = tex.get_texture("notes/10");
    t_moji = tex.get_texture("notes/moji_" + global_data.config->general.language);
    t_kusudama_star = tex.has_texture("notes/kusudama_star") ? tex.get_texture("notes/kusudama_star") : nullptr;
    if (tex.has_texture("notes/tetunagi_arm")) {
        t_tetunagi[0] = tex.get_texture("notes/tetunagi_don");
        t_tetunagi[1] = tex.get_texture("notes/tetunagi_katsu");
        t_tetunagi_arm = tex.get_texture("notes/tetunagi_arm");
    }
    t_moji_drumroll_mid = tex.get_texture("notes/moji_drumroll_mid");
    t_drumroll_big_tail = tex.get_texture("notes/drumroll_big_tail");
    t_drumroll_tail = tex.get_texture("notes/drumroll_tail");

    // Badge for the current speed: the cabinet has one per value (x1.1 .. x4);
    // fall back to the three coarse tiers when the skin does not ship them.
    // modifiers/score_method are fixed for this Player's lifetime, so the whole
    // badge set is resolved once here instead of every frame from draw_modifiers().
    auto speed_badge = [&] -> std::optional<TextureObject*> {
        if (modifiers.speed <= 10) {
            return std::nullopt;
        }
        static const std::pair<int, const char*> labels[] = {
            {11, "x1_1"}, {12, "x1_2"}, {13, "x1_3"}, {14, "x1_4"}, {15, "x1_5"}, {16, "x1_6"}, {17, "x1_7"},
            {18, "x1_8"}, {19, "x1_9"}, {20, "x2"},   {25, "x2_5"}, {30, "x3"},   {35, "x3_5"}, {40, "x4"}};
        const char* label = labels[0].second;
        for (const auto& [v, l] : labels) {
            if (modifiers.speed >= v) {
                label = l;
            }
        }
        std::string name = std::string("lane/mod_speed_") + label;
        if (tex.has_texture(name)) {
            return tex.get_texture(name);
        }
        if (modifiers.speed >= 40 && tex.has_texture("lane/mod_yonbai")) {
            return tex.get_texture("lane/mod_yonbai");
        }
        if (modifiers.speed >= 30 && tex.has_texture("lane/mod_sanbai")) {
            return tex.get_texture("lane/mod_sanbai");
        }
        if (tex.has_texture("lane/mod_baisaku")) {
            return tex.get_texture("lane/mod_baisaku");
        }
        return std::nullopt;
    };

    // Cabinet order: speed, doron, abekobe, random.
    t_badges.clear();
    if (auto sb = speed_badge()) {
        t_badges.push_back(*sb);
    }
    if (modifiers.display && tex.has_texture("lane/mod_doron")) {
        t_badges.push_back(tex.get_texture("lane/mod_doron"));
    }
    if (modifiers.inverse && tex.has_texture("lane/mod_abekobe")) {
        t_badges.push_back(tex.get_texture("lane/mod_abekobe"));
    }
    if (modifiers.random == 2 && tex.has_texture("lane/mod_detarame")) {
        t_badges.push_back(tex.get_texture("lane/mod_detarame"));
    } else if (modifiers.random == 1 && tex.has_texture("lane/mod_kimagure")) {
        t_badges.push_back(tex.get_texture("lane/mod_kimagure"));
    }
}

ResultData Player::get_result_score() {
    ResultData result = ResultData();
    result.score = score;
    result.good = good_count;
    result.ok = ok_count;
    result.bad = bad_count;
    result.max_combo = max_combo;
    result.total_drumroll = total_drumroll;
    result.hit_offset_sum_ms = hit_offset_sum_ms;
    result.hit_offset_count = hit_offset_count;
    if (dan_gauge) {
        result.gauge_length = dan_gauge->get_length() * 0.87f;
    } else if (gauge.has_value()) {
        result.gauge_length = gauge->get_length() * 0.87f;
    }
    if (dan_gauge) {
        result.cleared = dan_gauge->get_is_clear();
    } else if (gauge.has_value()) {
        result.cleared = gauge->get_is_clear();
    }
    if (skipped_run) {
        result.gauge_length = 0.0f;
        result.cleared = false;
    }
    return result;
}

static constexpr int MISS_STREAK_TINT = 6; // misses in a row that darken the Don and the background

AnimIndex Player::rest_anim() const {
    if (is_gogo_time) {
        return AnimIndex::DON_SABI;
    }
    return was_gauge_clear ? AnimIndex::DON_NORM_LOOP : AnimIndex::DON_NORMAL;
}

// (AnimIndex, (AnimState, priority))
static const std::map<AnimIndex, std::pair<Player::AnimState, int>> ANIM_TABLE = {
    {AnimIndex::DON_MISS, {Player::AnimState::DEFAULT, 1}},
    {AnimIndex::DON_MISS6, {Player::AnimState::DEFAULT, 1}},
    {AnimIndex::DON_NORMAL, {Player::AnimState::DEFAULT, 1}},
    {AnimIndex::DON_SABI, {Player::AnimState::DEFAULT, 1}},
    {AnimIndex::DON_NORM_LOOP, {Player::AnimState::DEFAULT, 1}},

    {AnimIndex::DON_COMBO, {Player::AnimState::ON_DEMAND, 2}},
    {AnimIndex::DON_FULL_COMBO, {Player::AnimState::ON_DEMAND, 2}},
    {AnimIndex::DON_FULL_GAGE, {Player::AnimState::ON_DEMAND, 2}},
    {AnimIndex::DON_SABI_START, {Player::AnimState::ON_DEMAND, 2}},
    {AnimIndex::DON_MISS_NORMAL, {Player::AnimState::ON_DEMAND, 2}},
    {AnimIndex::DON_NORM_UP, {Player::AnimState::ON_DEMAND, 2}},
    {AnimIndex::DON_NORM_DOWN, {Player::AnimState::ON_DEMAND, 2}},

    {AnimIndex::DON_BALLOON_FAILURE, {Player::AnimState::ON_DEMAND, 3}},
    {AnimIndex::DON_BALLOON_LOOP, {Player::AnimState::ON_DEMAND, 3}},
    {AnimIndex::DON_BALLOON_NOBEAT, {Player::AnimState::ON_DEMAND, 3}},
    {AnimIndex::DON_BALLOON_SUCCESS, {Player::AnimState::ON_DEMAND, 3}},
    {AnimIndex::DON_KUSU1P_FAILURE, {Player::AnimState::ON_DEMAND, 3}},
    {AnimIndex::DON_KUSU1P_IN, {Player::AnimState::ON_DEMAND, 3}},
    {AnimIndex::DON_KUSU1P_LOOP, {Player::AnimState::ON_DEMAND, 3}},
    {AnimIndex::DON_KUSU1P_NOBEAT, {Player::AnimState::ON_DEMAND, 3}},
    {AnimIndex::DON_KUSU1P_SUCCESS01, {Player::AnimState::ON_DEMAND, 3}},
};

std::pair<Player::AnimState, int> Player::lookup_anim_priority(AnimIndex idx) {
    const auto it = ANIM_TABLE.find(idx);
    if (it != ANIM_TABLE.end()) {
        return it->second;
    }
    return {AnimState::DEFAULT, 1}; // Fallback
}

void Player::apply_anim(AnimIndex idx) {
    auto [state, priority] = lookup_anim_priority(idx);
    const AnimationEntry entry{idx, state, priority};
    if (state == AnimState::DEFAULT) {
        default_state_anim = entry;
        if (!on_demand_state_anim.has_value()) {
            update_resolved_animation();
        }
    } else {
        // Only set on_demand if new priority >= existing priority
        if (!on_demand_state_anim.has_value() || priority >= on_demand_state_anim->priority) {
            on_demand_state_anim = entry;
            update_resolved_animation();
        }
        // else: lower priority, don't update
    }
}

void Player::update_resolved_animation() {
    AnimIndex target;
    if (on_demand_state_anim.has_value()) {
        target = on_demand_state_anim->index;
    } else if (default_state_anim.has_value()) {
        target = default_state_anim->index;
    } else {
        target = AnimIndex::DON_NORMAL;
    }

    // Only call set_anim if animation needs to change (avoid restarting)
    if (chara->get_animindex() != target) {
        // Set the fallback first then on_demand
        if (target == AnimIndex::DON_KUSU1P_IN || target == AnimIndex::DON_KUSU1P_LOOP) {
            chara->set_anim(AnimIndex::DON_KUSU1P_NOBEAT);
        } else if (default_state_anim.has_value()) {
            chara->set_anim(default_state_anim->index);
        }
        if (on_demand_state_anim.has_value()) {
            chara->set_anim(on_demand_state_anim->index);
        } else if (!default_state_anim.has_value()) {
            chara->set_anim(AnimIndex::DON_NORMAL);
        }
    }
}

void Player::on_demand_anim_finished() {
    on_demand_state_anim.reset();
}

void Player::on_miss() {
    miss_streak++;
    if (!is_gogo_time && miss_streak <= MISS_STREAK_TINT) {
        if (miss_streak == MISS_STREAK_TINT) {
            apply_anim(AnimIndex::DON_MISS6);
        } else if ((miss_streak > 0) && (chara->get_animindex() != AnimIndex::DON_MISS_NORMAL)) {
            apply_anim(AnimIndex::DON_MISS);
        }
    }
}

void Player::spawn_ending_anim(Background* background) {
    PlayerSoundScope audio_owner(player_num);
    ending_background = background;
    if (skipped_run) {
        ending_anim.reset();
        return;
    }
    if (!gauge.has_value() && !dan_gauge) {
        return;
    }
    bool is_clear = dan_gauge ? dan_gauge->get_is_clear() : gauge->get_is_clear();
    const char* kind;
    if (!is_clear) {
        ending_anim.emplace("FailAnimation", "fail_animation", is_2p);
        kind = "fail";
    } else if (bad_count == 0) {
        ending_anim.emplace("FCAnimation", "fc_animation", is_2p, ok_count == 0, kusudama_partner != nullptr);
        kind = (ok_count == 0) ? "donderful" : "full_combo";
        apply_anim(AnimIndex::DON_FULL_COMBO);
    } else {
        ending_anim.emplace("ClearAnimation", "clear_animation", is_2p);
        kind = "clear";
    }
    if (ending_background && ending_background->wants_handle_ending()) {
        ending_background->handle_ending(player_num, kind);
    }
    // a screen that plays its own ending would otherwise also hear this one's sounds and voice
    if (skip_ending_anim) {
        ending_anim.reset();
    }
}

void Player::reload_for_dan(std::optional<SongParser>& new_parser, int new_difficulty) {
    parser = new_parser;
    course = new_difficulty;

    don_notes.clear();
    kat_notes.clear();
    other_notes.clear();
    bomb_notes.clear();
    draw_note_list.clear();
    draw_note_buffer.clear();
    branch_m.clear();
    branch_e.clear();
    branch_n.clear();
    timeline.clear();
    timeline_buffer.clear();
    if (!is_2p) {
        camera_eases.clear();
        global_data.camera = CameraConfig();
    }
    draw_judge_list.clear();
    current_lyric.reset();
    judge_x = 0;
    judge_y = 0;
    gogo_time.reset();
    fireworks.reset();
    if (is_gogo_time) {
        is_gogo_time = false;
        apply_anim(rest_anim());
    }
    init_branch_indicator();

    gauge.reset();
    reset_chart();
    gauge.reset();          // reset_chart recreates gauge; discard it for dan mode
    branch_history.clear(); // switching charts: old song's branch decisions don't apply here
    input_log.clear();
    skipped_run = false;
}

void Player::handle_timeline(double ms_from_start) {
    update_camera(ms_from_start);
    if (timeline.empty() && timeline_buffer.empty()) {
        return;
    }
    for (auto i = std::ssize(timeline_buffer) - 1; i >= 0; i--) {
        handle_timeline_entry(ms_from_start, i);
    }
    while (!timeline.empty() && ms_from_start > timeline.front().start_time) {
        timeline_buffer.push_back(timeline.front());
        timeline.pop_front();
        handle_timeline_entry(ms_from_start, std::ssize(timeline_buffer) - 1);
    }
}

void Player::handle_timeline_entry(double ms_from_start, int buffer_index) {
    // NOTE: handlers may erase timeline_buffer[buffer_index]; take a copy and stop
    // dispatching as soon as the entry has been consumed.
    const TimelineObject entry = timeline_buffer[buffer_index];
    const size_t before = timeline_buffer.size();
    for (auto handler : {&Player::handle_bpmchange, &Player::handle_judgeposition, &Player::handle_gogotime,
                         &Player::handle_lyric, &Player::handle_camera}) {
        (this->*handler)(ms_from_start, entry, buffer_index);
        if (timeline_buffer.size() != before) {
            return;
        }
    }
}

void Player::play_drum_sound(DrumType type) {
    if (!platform_drum_hit(player_num, type == DrumType::DON)) {
        audio.play_player_sound(type == DrumType::DON ? don_hitsound : kat_hitsound, player_num,
                                VolumePreset::HITSOUND);
    }
}

double Player::autoplay_subdivision(double ms_from_start) const {
    return bpm == 0 ? 0 : std::trunc(ms_from_start / ((240000.0 / bpm) / 24.0));
}

void Player::autoplay_manager(double ms_from_start, double current_ms, std::optional<Background>& background) {
    if (!modifiers.auto_play) {
        return;
    }
    platform_drum_ready(player_num, don_hitsound, kat_hitsound);

    DrumType hit_type;
    if (is_drumroll || is_balloon) {
        if (mirrors_rolls) {
            return;
        }
        const double subdivision = autoplay_subdivision(ms_from_start);
        if (subdivision > last_subdivision) {
            last_subdivision = subdivision;
            hit_type = DrumType::DON;
            autoplay_hit_side = autoplay_hit_side == Side::LEFT ? Side::RIGHT : Side::LEFT;
            spawn_hit_effects(hit_type, autoplay_hit_side);
            play_drum_sound(DrumType::DON);
            check_note(ms_from_start, hit_type, current_ms);
        }
    } else {
        auto autoplay_hit = [&](DrumType type, bool big) {
            if (big) {
                spawn_hit_effects(type, Side::LEFT);
                spawn_hit_effects(type, Side::RIGHT);
            } else {
                autoplay_hit_side = autoplay_hit_side == Side::LEFT ? Side::RIGHT : Side::LEFT;
                spawn_hit_effects(type, autoplay_hit_side);
            }
        };

        const bool easy = difficulty <= static_cast<int>(Difficulty::NORMAL);
        const double bad_window = easy ? Timing::BAD_EASY : Timing::BAD;
        // the judged time sits mid-window so check_note lands the chosen judgment
        auto judged_ms = [&](const Note& note) {
            if (!autoplay_judge) {
                return ms_from_start;
            }
            const double good = easy ? Timing::GOOD_EASY : Timing::GOOD;
            const double ok = easy ? Timing::OK_EASY : Timing::OK;
            const Judgments judgment = autoplay_judge(note);
            return judgment == Judgments::GOOD ? note.hit_ms
                   : judgment == Judgments::OK ? note.hit_ms + (good + ok) / 2
                                               : note.hit_ms + (ok + bad_window) / 2;
        };

        while (!don_notes.empty() && ms_from_start >= don_notes.front().hit_ms) {
            if (ms_from_start > don_notes.front().hit_ms + bad_window) {
                break;
            }
            const size_t remaining = don_notes.size();
            hit_type = DrumType::DON;
            autoplay_hit(hit_type, don_notes.front().type == NoteType::DON_L);
            play_drum_sound(DrumType::DON);
            check_note(judged_ms(don_notes.front()), hit_type, current_ms);
            last_note_hit = current_ms;
            if (don_notes.size() == remaining) {
                break;
            }
        }

        while (!kat_notes.empty() && ms_from_start >= kat_notes.front().hit_ms) {
            if (ms_from_start > kat_notes.front().hit_ms + bad_window) {
                break;
            }
            const size_t remaining = kat_notes.size();
            hit_type = DrumType::KAT;
            autoplay_hit(hit_type, kat_notes.front().type == NoteType::KAT_L);
            play_drum_sound(DrumType::KAT);
            check_note(judged_ms(kat_notes.front()), hit_type, current_ms);
            if (kat_notes.size() == remaining) {
                break;
            }
        }
    }
}

void Player::update(double ms_from_start, double current_ms, std::optional<Background>& background) {
    PlayerSoundScope audio_owner(player_num);
    bg_hook = background.has_value() ? &background.value() : nullptr;

    if (replay_active && !modifiers.auto_play) {
        play_replay_hits(ms_from_start, current_ms);
    }
    begin_frame(std::min(ms_from_start, live_through_ms));
    draw_note_manager(ms_from_start);
    combo_display.update(current_ms, combo);
    if (combo_announce.has_value()) {
        combo_announce->update(current_ms);
    }
    if (papamama_popup.has_value()) {
        papamama_popup->update(current_ms);
    }
    drumroll_counter_manager(current_ms);
    balloon_counter_manager(current_ms);
    kusudama_counter_manager(current_ms);
    for (auto it = draw_judge_list.begin(); it != draw_judge_list.end();) {
        it->update(current_ms);
        if (it->is_finished()) {
            it = draw_judge_list.erase(it);
        } else {
            ++it;
        }
    }
    if (gogo_time.has_value()) {
        gogo_time->update(current_ms);
    }
    if (fireworks.has_value()) {
        fireworks->update(current_ms);
        if (fireworks->is_finished()) {
            fireworks.reset();
        }
    }
    if (lane_hit_effect.has_value()) {
        lane_hit_effect->update(current_ms);
        if (lane_hit_effect->is_finished()) {
            lane_hit_effect.reset();
        }
    }
    for (auto it = draw_drum_hit_list.begin(); it != draw_drum_hit_list.end();) {
        (*it)->update(current_ms);
        if ((*it)->is_finished()) {
            it = draw_drum_hit_list.erase(it);
        } else {
            ++it;
        }
    }
    handle_timeline(ms_from_start);

    for (auto it = draw_arc_list.begin(); it != draw_arc_list.end();) {
        it->update(current_ms);
        if (it->consume_note_finished()) {
            NoteType note_type = it->note_type;
            bool is_big = it->is_big;
            if (is_big) { // there should be a better way to do this
                if (note_type == NoteType::DON) {
                    note_type = NoteType::DON_L;
                } else if (note_type == NoteType::KAT) {
                    note_type = NoteType::KAT_L;
                }
            }
            if (note_type == NoteType::BALLOON_HEAD) {
                note_type = NoteType::DON_L;
            }
            if (!rainbow_arc) {
                gauge_hit_effect.emplace_back(note_type, is_big, arc_player() == PlayerNum::P2);
            }
        } else if (it->is_finished()) {
            it = draw_arc_list.erase(it);
        } else {
            ++it;
        }
    }

    for (auto it = gauge_hit_effect.begin(); it != gauge_hit_effect.end();) {
        it->update(current_ms);
        if (it->is_finished()) {
            it = gauge_hit_effect.erase(it);
        } else {
            ++it;
        }
    }
    score_counter.update(current_ms, score);
    autoplay_manager(ms_from_start, current_ms, background);
    handle_input(ms_from_start, current_ms, background);
    nameplate.update(current_ms);
    if (dan_gauge) {
        dan_gauge->update(current_ms);
    } else if (gauge.has_value()) {
        gauge->update(current_ms);
        if (background.has_value()) {
            background->handle_gauge(player_num, gauge->get_length() / 100.0f, gauge->get_is_clear(),
                                     gauge->get_is_rainbow());
            if (static_cast<int>(is_gogo_time) != last_reported_gogo) {
                last_reported_gogo = static_cast<int>(is_gogo_time);
                background->handle_gogo(player_num, is_gogo_time);
            }
            if (score != last_reported_score) {
                last_reported_score = score;
                background->handle_score(player_num, score);
            }
        }
        bool gauge_full_now = gauge->get_is_rainbow();
        if (gauge_full_now && !was_gauge_full) {
            apply_anim(rest_anim());
            apply_anim(AnimIndex::DON_FULL_GAGE);
        }
        was_gauge_full = gauge_full_now;
        const bool streak_now = miss_streak >= MISS_STREAK_TINT;
        if (streak_now != tinted_miss_streak || gauge_full_now != tinted_rainbow) {
            if (tinted_miss_streak && !streak_now) {
                apply_anim(rest_anim());
            }
            tinted_miss_streak = streak_now;
            tinted_rainbow = gauge_full_now;
            if (streak_now) {
                chara->set_tint({0, 0, 0, 255}, 0.35f);
            } else if (gauge_full_now) {
                chara->set_tint({125, 110, 5, 255}, 0.0f);
            } else {
                chara->set_tint({0, 0, 0, 255}, 0.0f);
            }
            if (background.has_value()) {
                background->handle_miss_streak(player_num, streak_now);
            }
        }
        const bool gauge_clear_now = gauge->get_is_clear();
        if (gauge_clear_now != was_gauge_clear) {
            was_gauge_clear = gauge_clear_now;
            apply_anim(rest_anim());
            apply_anim(gauge_clear_now ? AnimIndex::DON_NORM_UP : AnimIndex::DON_NORM_DOWN);
        }
        // balloon being hit vs. waiting for a hit
        if (is_balloon && !balloon_idle && current_ms - last_balloon_hit_ms > 400.0) {
            balloon_idle = true;
            apply_anim(AnimIndex::DON_BALLOON_NOBEAT);
        }
    }
    if (judge_counter.has_value()) {
        judge_counter->update(good_count, ok_count, bad_count, total_drumroll);
    }
    if (branch_indicator.has_value()) {
        branch_indicator->update(current_ms);
    }
    if (ending_anim.has_value()) {
        ending_anim->update(current_ms);
    }

    end_frame(std::min(ms_from_start, live_through_ms));
    if (!tempo_map.points.empty()) {
        chara->set_beat(tempo_map.beat_at(ms_from_start));
    }
    chara->set_bpm(bpm);
    chara->update(current_ms);

    // Check if on_demand animation has finished (chara fell back to default)
    if (on_demand_state_anim.has_value()) {
        AnimIndex current_anim = chara->get_animindex();
        if (current_anim != on_demand_state_anim->index) {
            auto [state, priority] = lookup_anim_priority(current_anim);
            if (state == AnimState::DEFAULT) {
                on_demand_anim_finished();
            } else {
                on_demand_state_anim = AnimationEntry{current_anim, state, priority};
            }
        }
    }

    // Update animation state every frame to ensure correct animation is playing
    update_resolved_animation();
}

void Player::draw(double ms_from_start, float x, float y) {
    PlayerSoundScope audio_owner(player_num);
    tex.draw_texture(t_lane_background, {.y = y});
    if (player_num == PlayerNum::AI || ai_lane) {
        tex.draw_texture(t_ai_lane_background, {.y = y});
    }
    if (branch_indicator.has_value()) {
        branch_indicator->draw(y);
    }
    if (gauge.has_value() && !hide_gauge) {
        if (arc_player() == PlayerNum::P2) { // the bottom gauge only when two play
            gauge->draw(y + tex.get_skin_config(SC::GAME_GAUGE_2P_OFFSET)->y);
        } else {
            gauge->draw(y);
        }
        if (bg_hook) {
            bg_hook->draw_gauge(player_num);
        }
    }
    tex.draw_texture(t_lane_hit_circle, {.x = judge_x, .y = y + judge_y});

    if (gogo_time.has_value() && !hide_gogo_flame) {
        gogo_time->draw(judge_x, y + judge_y);
    }
    if (lane_hit_effect.has_value()) {
        lane_hit_effect->draw(y);
    }
    if (fireworks.has_value()) {
        fireworks->draw();
    }
    draw_lane_cover(y);

    if (!hide_judgment) {
        for (Judgment& anim : draw_judge_list) {
            anim.draw_effect(judge_x, y + judge_y);
        }
    }
    {
        int scissor_x = get_scissor_x();
        int win_w = get_render_width();
        begin_scissor_mode(scissor_x, 0, win_w - scissor_x, get_render_height());
        draw_notes(ms_from_start, y);
        end_scissor_mode();
    }

    if (!hide_judgment) {
        const bool additive = std::ranges::any_of(draw_judge_list, &Judgment::uses_additive);
        if (additive) {
            begin_blend_mode(blend_mode::ADDITIVE);
        }
        for (Judgment& anim : draw_judge_list) {
            anim.draw_outer_effect(judge_x, y + judge_y);
            anim.draw_ray_effect(judge_x, y + judge_y);
        }
        if (additive) {
            end_blend_mode();
        }
        for (Judgment& anim : draw_judge_list) {
            anim.draw_text(judge_x, y + judge_y);
        }
    }

    draw_overlays(y);

    if (global_data.config->general.song_timer) {
        draw_song_timer(ms_from_start, y);
    }
}

void Player::draw_practice(double ms_from_start, float x, float y, bool draw_notes_on) {
    practice_lyric = true;
    tex.draw_texture(t_lane_background, {.y = y});
    if (player_num == PlayerNum::AI || ai_lane) {
        tex.draw_texture(t_ai_lane_background, {.y = y});
    }
    if (branch_indicator.has_value()) {
        branch_indicator->draw(y);
    }
    if (lane_hit_effect.has_value()) {
        lane_hit_effect->draw(y);
    }
    tex.draw_texture(t_lane_hit_circle, {.x = judge_x, .y = y + judge_y});

    if (gogo_time.has_value()) {
        gogo_time->draw(judge_x, y + judge_y);
    }
    if (fireworks.has_value()) {
        fireworks->draw();
    }
    draw_lane_cover(y);

    if (!hide_judgment) {
        for (Judgment& anim : draw_judge_list) {
            anim.draw_effect(judge_x, y + judge_y);
        }
    }

    if (draw_notes_on) {
        int scissor_x = get_scissor_x();
        int win_w = get_render_width();
        begin_scissor_mode(scissor_x, 0, win_w - scissor_x, get_render_height());
        draw_notes(ms_from_start, y);
        end_scissor_mode();
    }

    if (!hide_judgment) {
        const bool additive = std::ranges::any_of(draw_judge_list, &Judgment::uses_additive);
        if (additive) {
            begin_blend_mode(blend_mode::ADDITIVE);
        }
        for (Judgment& anim : draw_judge_list) {
            anim.draw_outer_effect(judge_x, y + judge_y);
            anim.draw_ray_effect(judge_x, y + judge_y);
        }
        if (additive) {
            end_blend_mode();
        }
        for (Judgment& anim : draw_judge_list) {
            anim.draw_text(judge_x, y + judge_y);
        }
    }

    draw_overlays(y);
}

JudgeParams Player::judge_params() const {
    JudgeParams p;
    if (parser.has_value()) {
        p.start_delay = parser->start_delay;
        p.parse_player = static_cast<int>(parser->player_num);
    }
    p.audio_end_ms = audio_end_ms;
    p.dan = is_dan;
    return p;
}

void Player::set_audio_end(double chart_ms) {
    audio_end_ms = chart_ms;
    if (scroll_type != ScrollType::NMSCROLL && end_time > chart_ms) {
        reset_chart();
    }
}

void Player::reset_chart() {
    if (!parser.has_value()) {
        return;
    }

    draw_note_list.clear();
    draw_note_buffer.clear();
    barlines.clear();

    difficulty = course;
    auto [notes, branch_m_temp, branch_e_temp, branch_n_temp] = parser->notes_to_position(course);
    prepare_chart(notes, branch_m_temp, branch_e_temp, branch_n_temp, modifiers, audio_end_ms);

    bpm = parser->metadata.bpm;
    scroll_type = notes.scroll_type;
    tempo_map = notes.tempo_map;
    draw_note_list.assign(notes.notes.begin(), notes.notes.end());
    std::ranges::sort(draw_note_list, {}, &Note::load_ms);

    load_chart(notes, std::move(branch_m_temp), std::move(branch_e_temp), std::move(branch_n_temp),
               parser->metadata.course_data, audio_end_ms);
    end_time = judge_end_ms();

    partner_times.clear();
    big_times.clear();
    auto add_partner_times = [&](const NoteList& list) {
        for (const Note& note : list.notes) {
            if (note.partner) {
                partner_times.insert(std::llround(note.hit_ms));
            }
            if (note.type == NoteType::DON_L || note.type == NoteType::KAT_L) {
                big_times.insert(big_key(note));
            }
        }
    };
    add_partner_times(notes);
    for (const auto* branch : {&branch_m, &branch_e, &branch_n}) {
        for (const NoteList& section : *branch) {
            add_partner_times(section);
        }
    }

    this->timeline.clear();
    std::ranges::copy_if(notes.timeline, std::back_inserter(this->timeline),
                         [](const TimelineObject& t) { return !is_judge_timeline_entry(t); });
    last_jpos_key = {-1e300, -1};
    last_drumroll_color_time = -1e300;

    // Rasterize every #LYRIC glyph now, in one go: otherwise each new line with an
    // unseen character rebuilt the lyric-size font atlas mid-song (a ~20 ms hitch
    // per line).
    {
        std::string all_lyrics;
        for (const TimelineObject& t : this->timeline) {
            if (t.lyric.has_value()) {
                all_lyrics += t.lyric.value();
            }
        }
        if (!all_lyrics.empty()) {
            const SkinInfo* lyric_cfg = tex.get_skin_config(SC::LYRIC);
            int lyric_font = (lyric_cfg && lyric_cfg->font_size > 0) ? lyric_cfg->font_size
                                                                     : static_cast<int>(40 * tex.screen_scale);
            font_manager.register_text(all_lyrics, lyric_font);
        }
        std::erase_if(lyric_labels, [&](const auto& label) {
            return std::ranges::none_of(this->timeline, [&](const TimelineObject& t) {
                return t.lyric.has_value() && *t.lyric == label.first;
            });
        });
        constexpr size_t MAX_LYRIC_LABELS = 64;
        for (const TimelineObject& t : this->timeline) {
            if (!platform_async_text_build() || lyric_labels.size() >= MAX_LYRIC_LABELS) {
                break;
            }
            if (t.lyric.has_value() && !lyric_labels.contains(*t.lyric)) {
                lyric_labels.emplace(*t.lyric, make_lyric_label(*t.lyric));
            }
        }
    }

    std::ranges::stable_sort(this->timeline, {}, &TimelineObject::start_time);

    last_subdivision = -1;
    gauge = Gauge(judgeable_note_count, gauge_difficulty, gauge_stars, player_num);
}

std::optional<Note> Player::get_first_note() {
    if (draw_note_list.empty()) {
        return std::nullopt;
    }
    // #BMSCROLL / #HBSCROLL: a note can be on screen long before it comes up (a slow #SCROLL, a
    // beat count that stops or runs back), so the earliest-loading note says nothing about how
    // long the lead-in has to be; take the first note to hit
    if (scroll_type != ScrollType::NMSCROLL) {
        auto first = std::ranges::min_element(draw_note_list, [](const Note& a, const Note& b) {
            if ((a.type == NoteType::BARLINE) != (b.type == NoteType::BARLINE)) {
                return b.type == NoteType::BARLINE;
            }
            return a.hit_ms < b.hit_ms;
        });
        return *first;
    }
    auto first = std::ranges::find_if(draw_note_list, [](const Note& n) { return n.type != NoteType::BARLINE; });
    return first != draw_note_list.end() ? *first : draw_note_list.front();
}

// #BMSCROLL / #HBSCROLL: distance = beats to the note, so the field speeds up and slows down
// with the tempo and stops during a #DELAY. Otherwise: time to the note at the note's own BPM.
float Player::get_position_x(const Note& note, double current_ms) {
    if (scroll_type != ScrollType::NMSCROLL) {
        double beats = tempo_map.beat_at(note.hit_ms) - tempo_map.beat_at(current_ms);
        return JudgePos::X + beats / 4 * note.scroll_x * scroll_distance();
    }
    float speedx = note.bpm / 240000 * note.scroll_x * scroll_distance();
    return JudgePos::X + (note.hit_ms - current_ms) * speedx;
}

float Player::get_position_y(const Note& note, double current_ms) {
    if (scroll_type != ScrollType::NMSCROLL) {
        double beats = tempo_map.beat_at(note.hit_ms) - tempo_map.beat_at(current_ms);
        return beats / 4 * note.scroll_y * scroll_distance();
    }
    float speedy = note.bpm / 240000 * note.scroll_y * scroll_distance();
    return (note.hit_ms - current_ms) * speedy;
}

void Player::handle_gogotime(double ms_from_start, const TimelineObject& timeline_object, int buffer_index) {
    if (timeline_object.start_time > ms_from_start) {
        return;
    }
    if (!timeline_object.gogo_time.has_value()) {
        return;
    }

    is_gogo_time = timeline_object.gogo_time.value();

    if (is_gogo_time) {
        gogo_time = GogoTime();
        fireworks = Fireworks();
        apply_anim(AnimIndex::DON_SABI);
        apply_anim(AnimIndex::DON_SABI_START);
    } else {
        gogo_time.reset();
        if (0 < miss_streak && miss_streak < MISS_STREAK_TINT) {
            apply_anim(AnimIndex::DON_MISS);
        } else if (0 < miss_streak) {
            apply_anim(AnimIndex::DON_MISS6);
        } else if (chara->get_animindex() != AnimIndex::DON_MISS_NORMAL) {
            apply_anim(rest_anim());
        }
    }

    if (buffer_index != std::ssize(timeline_buffer) - 1) {
        timeline_buffer[buffer_index] = std::move(timeline_buffer.back());
    }
    timeline_buffer.pop_back();
}

void Player::handle_judgeposition(double ms_from_start, const TimelineObject& timeline_object, int buffer_index) {
    if (timeline_object.start_time > ms_from_start) {
        return;
    }
    if (!timeline_object.judge_pos_x.has_value()) {
        return;
    }
    if (!timeline_object.judge_pos_y.has_value()) {
        return;
    }
    if (!timeline_object.delta_x.has_value()) {
        return;
    }
    if (!timeline_object.delta_y.has_value()) {
        return;
    }

    const std::pair<double, int> key{timeline_object.start_time, timeline_object.seq};
    const bool newest = key >= last_jpos_key;
    if (newest) {
        last_jpos_key = key;
    }

    if (newest && timeline_object.start_time <= ms_from_start && ms_from_start <= timeline_object.end_time) {
        double duration = timeline_object.end_time - timeline_object.start_time;
        if (duration > 0) {
            double t = (ms_from_start - timeline_object.start_time) / duration;
            t = std::max(0.0, std::min(1.0, t));

            judge_x = (timeline_object.judge_pos_x.value() + (timeline_object.delta_x.value() * t)) * tex.screen_scale;
            judge_y = (timeline_object.judge_pos_y.value() + (timeline_object.delta_y.value() * t)) * tex.screen_scale;
        } else {
            judge_x = (timeline_object.judge_pos_x.value() + timeline_object.delta_x.value()) * tex.screen_scale;
            judge_y = (timeline_object.judge_pos_y.value() + timeline_object.delta_y.value()) * tex.screen_scale;
        }
    }

    if (ms_from_start > timeline_object.end_time) {
        if (newest) {
            judge_x = (timeline_object.judge_pos_x.value() + timeline_object.delta_x.value()) * tex.screen_scale;
            judge_y = (timeline_object.judge_pos_y.value() + timeline_object.delta_y.value()) * tex.screen_scale;
        }

        if (buffer_index != std::ssize(timeline_buffer) - 1) {
            timeline_buffer[buffer_index] = std::move(timeline_buffer.back());
        }
        timeline_buffer.pop_back();
    }
}

void Player::handle_bpmchange(double ms_from_start, const TimelineObject& timeline_object, int buffer_index) {
    if (timeline_object.start_time > ms_from_start) {
        return;
    }
    if (!timeline_object.bpm.has_value()) {
        return;
    }

    // Negative in #HBSCROLL / #BMSCROLL charts that run the field backwards; animations and
    // autoplay only want the tempo
    bpm = std::abs(timeline_object.bpm.value());
    last_subdivision = std::min(last_subdivision, autoplay_subdivision(ms_from_start));

    if (buffer_index != std::ssize(timeline_buffer) - 1) {
        timeline_buffer[buffer_index] = std::move(timeline_buffer.back());
    }
    timeline_buffer.pop_back();
}

std::shared_ptr<OutlinedText> Player::make_lyric_label(const std::string& lyric) const {
    const SkinInfo* lyric_cfg = tex.get_skin_config(SC::LYRIC);
    int font_size =
        (lyric_cfg && lyric_cfg->font_size > 0) ? lyric_cfg->font_size : static_cast<int>(40 * tex.screen_scale);
    float outline = (lyric_cfg && lyric_cfg->outline >= 0) ? lyric_cfg->outline : 4.0f * tex.screen_scale;
    return std::make_shared<OutlinedText>(lyric, font_size, Color::WHITE, Color::BLUE, false, outline);
}

void Player::handle_lyric(double ms_from_start, const TimelineObject& timeline_object, int buffer_index) {
    if (timeline_object.start_time > ms_from_start) {
        return;
    }
    if (!timeline_object.lyric.has_value()) {
        return;
    }

    const std::string& lyric = timeline_object.lyric.value();
    auto made = lyric_labels.find(lyric);
    current_lyric = made != lyric_labels.end() ? made->second : make_lyric_label(lyric);
    if (buffer_index != std::ssize(timeline_buffer) - 1) {
        timeline_buffer[buffer_index] = std::move(timeline_buffer.back());
    }
    timeline_buffer.pop_back();
}

static double ease_progress(double t, EaseDir dir, EaseCalc calc) {
    t = std::clamp(t, 0.0, 1.0);
    auto in = [calc](double x) {
        switch (calc) {
        case EaseCalc::CUBIC:
            return x * x * x;
        case EaseCalc::QUARTIC:
            return x * x * x * x;
        case EaseCalc::QUINTIC:
            return x * x * x * x * x;
        case EaseCalc::SINUSOIDAL:
            return 1.0 - std::cos(x * M_PI / 2.0);
        case EaseCalc::EXPONENTIAL:
            return x == 0.0 ? 0.0 : std::pow(2.0, 10.0 * (x - 1.0));
        case EaseCalc::CIRCULAR:
            return 1.0 - std::sqrt(1.0 - x * x);
        default:
            return x;
        }
    };
    if (dir == EaseDir::IN_) {
        return in(t);
    }
    if (dir == EaseDir::OUT_) {
        return 1.0 - in(1.0 - t);
    }
    return t < 0.5 ? in(t * 2.0) / 2.0 : 1.0 - in((1.0 - t) * 2.0) / 2.0;
}

static void apply_camera_prop(CamProp prop, float v) {
    CameraConfig& c = global_data.camera;
    switch (prop) {
    case CamProp::H_OFFSET:
        c.offset.x = v;
        break;
    case CamProp::V_OFFSET:
        c.offset.y = v;
        break;
    case CamProp::ZOOM:
        c.zoom = v;
        break;
    case CamProp::ROTATION:
        c.rotation = v;
        break;
    case CamProp::H_SCALE:
        c.h_scale = v;
        break;
    case CamProp::V_SCALE:
        c.v_scale = v;
        break;
    default:
        break;
    }
}

// TJAPlayer3-Extended camera commands drive the global camera; only P1 owns it.
void Player::handle_camera(double ms_from_start, const TimelineObject& timeline_object, int buffer_index) {
    if (timeline_object.start_time > ms_from_start) {
        return;
    }
    if (!timeline_object.cam.has_value()) {
        return;
    }

    if (!is_2p) {
        const CameraEvent& ev = timeline_object.cam.value();
        if (ev.prop == CamProp::RESET) {
            camera_eases.clear();
            Color border = global_data.camera.border_color;
            global_data.camera = CameraConfig();
            global_data.camera.border_color = border;
        } else if (ev.prop == CamProp::BORDER_COLOR) {
            global_data.camera.border_color = {static_cast<unsigned char>(std::clamp(ev.from, 0.0, 255.0)),
                                               static_cast<unsigned char>(std::clamp(ev.to, 0.0, 255.0)),
                                               static_cast<unsigned char>(std::clamp(ev.extra, 0.0, 255.0)), 255};
        } else if (ev.ease) {
            std::erase_if(camera_eases, [&](const TimelineObject& t) { return t.cam->prop == ev.prop; });
            camera_eases.push_back(timeline_object);
        } else {
            std::erase_if(camera_eases, [&](const TimelineObject& t) { return t.cam->prop == ev.prop; });
            apply_camera_prop(ev.prop, ev.to);
        }
    }
    if (buffer_index != std::ssize(timeline_buffer) - 1) {
        timeline_buffer[buffer_index] = std::move(timeline_buffer.back());
    }
    timeline_buffer.pop_back();
}

void Player::update_camera(double ms_from_start) {
    for (const TimelineObject& t : camera_eases) {
        const CameraEvent& ev = t.cam.value();
        double len = t.end_time - t.start_time;
        double p = len > 0 ? (ms_from_start - t.start_time) / len : 1.0;
        double e = ease_progress(p, ev.dir, ev.calc);
        apply_camera_prop(ev.prop, ev.from + (ev.to - ev.from) * e);
    }
    std::erase_if(camera_eases, [&](const TimelineObject& t) { return ms_from_start >= t.end_time; });
}

void Player::draw_note_manager(double current_ms) {
    current_ms += visual_offset;
    while (!draw_note_list.empty() && current_ms >= draw_note_list.front().load_ms) {
        Note current_note = draw_note_list.front();
        draw_note_list.pop_front();

        if (current_note.type >= NoteType::ROLL_HEAD && current_note.type <= NoteType::BALLOON_HEAD) {
            auto pos = std::ranges::lower_bound(draw_note_buffer, current_note,
                                                [](const auto& a, const auto& b) { return a.index < b.index; });
            draw_note_buffer.insert(pos, current_note);

            auto tail_it = std::ranges::find_if(draw_note_list, [&current_note](const auto& note) {
                return note.type == NoteType::TAIL && note.index > current_note.index;
            });

            if (tail_it != draw_note_list.end()) {
                const auto& tail_note = *tail_it;

                pos = std::ranges::lower_bound(draw_note_buffer, tail_note,
                                               [](const auto& a, const auto& b) { return a.index < b.index; });
                draw_note_buffer.insert(pos, tail_note);

                draw_note_list.erase(tail_it);
            }
        } else if (current_note.type == NoteType::BARLINE) {
            auto pos = std::ranges::lower_bound(barlines, current_note,
                                                [](const auto& a, const auto& b) { return a.index < b.index; });
            barlines.insert(pos, current_note);
        } else {
            auto pos = std::ranges::lower_bound(draw_note_buffer, current_note,
                                                [](const auto& a, const auto& b) { return a.index < b.index; });
            draw_note_buffer.insert(pos, current_note);
        }
    }

    std::erase_if(barlines, [current_ms](const Note& n) { return current_ms >= n.unload_ms; });

    if (draw_note_buffer.empty()) {
        return;
    }

    if (is_drumroll && !other_notes.empty()) {
        int active_drumroll_index = other_notes.front().index;
        auto drumroll_it = std::ranges::lower_bound(draw_note_buffer, active_drumroll_index, {}, &Note::index);
        if (drumroll_it != draw_note_buffer.end() && drumroll_it->index == active_drumroll_index &&
            (drumroll_it->type == NoteType::ROLL_HEAD || drumroll_it->type == NoteType::ROLL_HEAD_L) &&
            drumroll_it->color.has_value() && last_drumroll_color_time + 16.67f < current_ms) {
            last_drumroll_color_time = current_ms;
            drumroll_it->color = std::min(255, drumroll_it->color.value() + 1);
        }
    }

    std::erase_if(draw_note_buffer, [current_ms](const Note& n) { return current_ms >= n.unload_ms; });
}

void Player::on_judgment(const Note& note, Judgments judgment, std::optional<DrumType> hit_drum) {
    const bool big = note.type == NoteType::DON_L || note.type == NoteType::KAT_L;
    if (judgment == Judgments::BAD) {
        on_miss();
        if (note.type == NoteType::BOMB) {
            audio.play_player_sound("bomb", player_num, VolumePreset::HITSOUND);
        }
        if (hit_drum.has_value()) {
            draw_judge_list.emplace_back(Judgments::BAD, big);
            auto it = std::ranges::lower_bound(draw_note_buffer, note.index, {}, &Note::index);
            if (it != draw_note_buffer.end() && *it == note) {
                draw_note_buffer.erase(it);
            }
        }
    } else {
        if (judgment == Judgments::OK || draw_judge_list.size() < 7) {
            draw_judge_list.emplace_back(judgment, big);
        }
        lane_hit_effect = LaneHitEffect(hit_drum.value_or(DrumType::DON), judgment);
    }

    if (dan_gauge || gauge.has_value()) {
        Gauge& g = dan_gauge ? *dan_gauge : *gauge;
        if (judgment == Judgments::GOOD) {
            g.add_good();
        } else if (judgment == Judgments::OK) {
            g.add_ok();
        } else {
            g.add_bad();
        }
    }
    if (bg_hook) {
        const PlayerNum pn = PlayerNum(1 + is_2p);
        if (judgment == Judgments::GOOD) {
            bg_hook->handle_good(pn);
        } else if (judgment == Judgments::OK) {
            bg_hook->handle_ok(pn);
        } else {
            bg_hook->handle_bad(pn);
        }
    }
    if (on_note_judged) {
        on_note_judged(note, judgment);
    }
}

void Player::on_note_correct(const Note& note, double current_ms) {
    apply_anim(rest_anim());
    if (note.type < NoteType::BALLOON_HEAD) {
        if ((miss_streak > 0 || combo % 10 == 0) && !is_gogo_time) {
            apply_anim(AnimIndex::DON_COMBO);
        }
        if (combo % 100 == 0) {
            combo_announce = ComboAnnounce(combo, current_ms, player_num);
        }
    }

    if (note.type != NoteType::KUSUDAMA) {
        bool is_big =
            note.type == NoteType::DON_L || note.type == NoteType::KAT_L || note.type == NoteType::BALLOON_HEAD;
        const int rare = rare_order(note);
        if (rare >= 0) {
            rare_hit_mask |= 1u << rare;
        }
        draw_arc_list.emplace_back(note.type, current_ms, arc_player(), is_big, note.type == NoteType::BALLOON_HEAD,
                                   judge_x, judge_y, rainbow_arc, synchro(note), fade_arc,
                                   rare >= 0 ? rare_keys[rare % rare_keys.size()] : std::string{});
    }
    auto it = std::ranges::lower_bound(draw_note_buffer, note.index, {}, &Note::index);
    if (it != draw_note_buffer.end() && *it == note) {
        draw_note_buffer.erase(it);
    }
    miss_streak = 0;
}

void Player::on_score_popup(int amount, bool tick) {
    score_counter.add_popup(amount, tick);
}

void Player::on_drumroll_hit(DrumType drum_type, double current_ms) {
    if (on_roll_hit) {
        on_roll_hit(drum_type);
    }
    const bool is_big = !other_notes.empty() && other_notes.front().type == NoteType::ROLL_HEAD_L;
    draw_arc_list.emplace_back(NoteType(drum_type), current_ms, arc_player(), is_big, false, 0.0f, 0.0f, rainbow_arc,
                               false, fade_arc);
    if (curr_drumroll_count == 1) {
        drumroll_counter.reset(); // an equal count left by the last roll would not restart the animations
    }
    if (bg_hook) {
        bg_hook->handle_drumroll(PlayerNum(is_2p + 1));
    }
    if (draw_note_buffer.empty() || other_notes.empty()) {
        return;
    }
    int active_drumroll_index = other_notes[0].index;
    auto drumroll_it = std::ranges::lower_bound(draw_note_buffer, active_drumroll_index, {}, &Note::index);
    if (drumroll_it != draw_note_buffer.end() && drumroll_it->index == active_drumroll_index &&
        (drumroll_it->type == NoteType::ROLL_HEAD || drumroll_it->type == NoteType::ROLL_HEAD_L) &&
        drumroll_it->color.has_value()) {
        drumroll_it->color.value() = std::max(0, 255 - (curr_drumroll_count * 10));
    }
}

void Player::on_balloon_start() {
    balloon_idle = true; // should not set animation DON_BALLOON_NOBEAT here
}

void Player::on_balloon_hit(const Note& balloon, double current_ms, bool popped) {
    if (on_roll_hit) {
        on_roll_hit(DrumType::DON);
    }
    if (!balloon_counter.has_value() || balloon_counter->has_popped()) {
        balloon_counter = BalloonCounter(balloon.count.value(), is_2p);
        balloon_popped = false;
    }
    if (balloon_idle) {
        balloon_idle = false;
        apply_anim(AnimIndex::DON_BALLOON_LOOP);
    }
    last_balloon_hit_ms = current_ms;
    beside_kusudama = false;
    if (bg_hook) {
        bg_hook->handle_balloon(PlayerNum(is_2p + 1), balloon.count.value() - curr_balloon_count);
    }
    if (popped) {
        balloon_counter->update(current_ms, curr_balloon_count);
        audio.play_player_sound("balloon_pop", player_num, VolumePreset::HITSOUND);
        // Apply SUCCESS animation immediately when popped
        if (!balloon_popped) {
            balloon_popped = true;
            apply_anim(AnimIndex::DON_BALLOON_SUCCESS);
        }
    }
}

void Player::on_balloon_missed() {
    if (bg_hook) {
        bg_hook->handle_balloon_end(PlayerNum(is_2p + 1));
    }
}

void Player::on_kusudama_hit(JudgeCore* owner_judge, int total, double current_ms, bool popped) {
    Player* owner = static_cast<Player*>(owner_judge); // every lane on screen is a Player
    if (owner->kusudama_counter.has_value() && owner->kusudama_counter->has_missed()) {
        owner->kusudama_counter.reset();
    }
    if (!owner->kusudama_counter.has_value()) {
        owner->kusudama_counter = KusudamaCounter(total);
        beside_kusudama = false;
        if (kusudama_partner) {
            kusudama_partner->beside_kusudama = false;
        }
    }
    beside_kusudama = true;
    if (Player* p = kusudama_partner;
        p && p->is_balloon && !p->other_notes.empty() && p->other_notes.front().type == NoteType::KUSUDAMA) {
        p->beside_kusudama = true;
    }
    if (bg_hook) {
        bg_hook->handle_kusudama(PlayerNum(is_2p + 1));
    }
    owner->kusudama_counter->update(current_ms, owner->kusudama_shared_hits);
    if (!kusu_anim) {
        kusu_anim = true;
        apply_anim(AnimIndex::DON_KUSU1P_NOBEAT);
        apply_anim(AnimIndex::DON_KUSU1P_IN);
    } else {
        apply_anim(AnimIndex::DON_KUSU1P_LOOP);
    }
    if (popped) {
        audio.play_player_sound("kusudama_pop", PlayerNum::ALL, VolumePreset::HITSOUND);
        owner->end_kusu_anim(kusudama_chara_pos() ? AnimIndex::DON_KUSU1P_SUCCESS01 : AnimIndex::DON_KUSU1P_FAILURE);
    }
}

void Player::end_kusu_anim(AnimIndex anim) {
    for (Player* p : {this, kusudama_partner}) {
        if (p && p->kusu_anim) {
            p->kusu_anim = false;
            p->apply_anim(p->rest_anim());
            p->apply_anim(anim);
        }
    }
}

std::optional<std::array<float, 3>> Player::kusudama_chara_pos() {
    if (!beside_kusudama || stage_chara) {
        return std::nullopt;
    }
    for (Player* p : {this, kusudama_partner}) {
        if (p && p->kusudama_counter.has_value()) {
            return p->kusudama_counter->chara_pos(is_2p);
        }
    }
    return std::nullopt;
}

void Player::draw_kusudama() {
    kusudama_counter->draw_back();
    for (Player* p : {this, kusudama_partner}) {
        if (!p) {
            continue;
        }
        if (const auto pos = p->kusudama_chara_pos()) {
            p->chara->set_mirror(p->is_2p);
            p->chara->draw((*pos)[0], (*pos)[1], (*pos)[2]);
        }
    }
    kusudama_counter->draw();
}

void Player::on_branch_merged(BranchDifficulty chosen, const std::deque<Note>& notes, const NoteList& section) {
    draw_note_list.insert(draw_note_list.end(), notes.begin(), notes.end());
    std::ranges::sort(draw_note_list, {}, &Note::load_ms);
    std::deque<TimelineObject> visual;
    std::ranges::copy_if(section.timeline, std::back_inserter(visual),
                         [](const TimelineObject& t) { return !is_judge_timeline_entry(t); });
    timeline.insert(timeline.end(), visual.begin(), visual.end());
    std::ranges::stable_sort(timeline, {}, &TimelineObject::start_time);

    if (!branch_indicator.has_value() || branch_indicator->difficulty == chosen) {
        return;
    }

    BranchIndicator::Direction direction;
    if (chosen > branch_indicator->difficulty) {
        direction = BranchIndicator::Direction::UP;
    } else {
        direction = BranchIndicator::Direction::DOWN;
    }

    branch_indicator->change_level(chosen, direction);
}

void Player::drumroll_counter_manager(double current_ms) {
    // a roll with no hits yet must not overwrite the previous roll's count, which may still be fading out
    const bool hit_active_roll = is_drumroll && curr_drumroll_count > 0;
    if (hit_active_roll && drumroll_counter == std::nullopt) {
        drumroll_counter = DrumrollCounter(player_num);
    }

    if (drumroll_counter.has_value()) {
        if (drumroll_counter->is_finished() && !hit_active_roll) {
            drumroll_counter.reset();
        } else if (hit_active_roll) {
            drumroll_counter->update(current_ms, curr_drumroll_count);
        } else {
            drumroll_counter->update_animations(current_ms);
        }
    }
}

void Player::balloon_counter_manager(double current_ms) {
    if (!is_balloon && balloon_idle && !balloon_counter.has_value()) { // never hit
        balloon_idle = false;
        apply_anim(rest_anim());
    }
    if (!is_balloon && balloon_counter.has_value() && !balloon_counter->has_popped()) {
        balloon_counter.reset();
        apply_anim(AnimIndex::DON_BALLOON_FAILURE);
    }
    if (balloon_counter.has_value()) {
        balloon_counter->update(current_ms, curr_balloon_count);
        // Check has_popped() BEFORE is_finished() to avoid missing the SUCCESS animation
        if (!balloon_popped && balloon_counter->has_popped()) {
            balloon_popped = true;
            apply_anim(AnimIndex::DON_BALLOON_SUCCESS);
        }
        if (balloon_counter->is_finished()) {
            balloon_counter.reset();
        }
    }
}

void Player::kusudama_counter_manager(double current_ms) {
    if (!is_balloon && kusudama_counter.has_value() && !kusudama_counter->has_popped()) {
        if (kusudama_counter->can_miss()) {
            kusudama_counter->miss(current_ms);
            end_kusu_anim();
            audio.play_player_sound("kusudama_fail", PlayerNum::ALL, VolumePreset::SOUND);
            if (kusudama_partner) {
                audio.play_sound("kusudama_fail_voice_1p", VolumePreset::VOICE);
                audio.play_sound("kusudama_fail_voice_2p", VolumePreset::VOICE);
            } else {
                audio.play_sound("kusudama_fail_voice", VolumePreset::VOICE);
            }
        } else {
            kusudama_counter.reset();
            end_kusu_anim();
        }
    }
    if (kusudama_counter.has_value()) {
        kusudama_counter->update(current_ms, kusudama_shared_hits);
        if (kusudama_counter->is_finished()) {
            kusudama_counter.reset();
        }
    }
}

void Player::cut_to_end(double now, int prev_good, int prev_ok, int prev_bad) {
    draw_note_list.clear();
    draw_note_buffer.clear();
    don_notes.clear();
    kat_notes.clear();
    other_notes.clear();
    bomb_notes.clear();
    barlines.clear();
    branch_m.clear();
    branch_e.clear();
    branch_n.clear();
    timeline.clear();
    judge_timeline.clear();
    is_drumroll = false;
    is_balloon = false;
    drumroll_counter.reset();
    balloon_counter.reset();
    kusudama_counter.reset();
    kusu_anim = false;
    on_demand_state_anim.reset();
    end_time = now - 1000.0;

    skipped_run = true;
    int song_good = good_count - prev_good;
    int song_ok = ok_count - prev_ok;
    bad_count = prev_bad + std::max(0, judgeable_note_count - song_good - song_ok);
}

void Player::spawn_hit_effects(DrumType drum_type, Side side) {
    lane_hit_effect = LaneHitEffect(drum_type, Judgments::BAD); // judgment parameter workaround
    if (draw_drum_hit_list.size() < 4) {
        draw_drum_hit_list.push_back(std::make_unique<DrumHitEffect>(drum_type, side));
    }
}

void Player::allow_papamama() {
    if (!parser.has_value()) {
        return;
    }
    const auto& courses = parser->metadata.course_data;
    auto it = courses.find(difficulty);
    if (it != courses.end() && it->second.papamama) {
        input_player = PlayerNum::ALL;
        papamama_popup.emplace("Papamama", "papamama");
    }
}

void Player::play_replay_hits(double ms_from_start, double current_ms) {
    platform_drum_ready(player_num, don_hitsound, kat_hitsound);
    draw_note_manager(ms_from_start);
    while (replay_cursor < replay_log.size() && replay_log[replay_cursor].first <= ms_from_start) {
        const double frame_ms = replay_log[replay_cursor].first;
        begin_frame(frame_ms);
        for (; replay_cursor < replay_log.size() && replay_log[replay_cursor].first == frame_ms; ++replay_cursor) {
            const InputLogType type = replay_log[replay_cursor].second;
            const DrumType drum_type = drum_of(type);
            const Side side = (type == InputLogType::DON_L || type == InputLogType::KAT_L) ? Side::LEFT : Side::RIGHT;
            spawn_hit_effects(drum_type, side);
            play_drum_sound(drum_type);
            check_note(frame_ms, drum_type, current_ms);
        }
        end_frame(frame_ms);
    }
}

void Player::mirror_roll_hit(DrumType drum_type, double current_ms) {
    if (!is_drumroll && !is_balloon) {
        return;
    }
    PlayerSoundScope audio_owner(player_num);
    autoplay_hit_side = autoplay_hit_side == Side::LEFT ? Side::RIGHT : Side::LEFT;
    spawn_hit_effects(drum_type, autoplay_hit_side);
    play_drum_sound(drum_type);
    check_note(0, drum_type, current_ms); // the time only matters for notes
}

void Player::handle_input(double ms_from_start, double current_ms, std::optional<Background>& background) {
    PlayerSoundScope audio_owner(player_num);
    if (modifiers.auto_play) {
        return;
    }

    if (replay_active) {
        return;
    }

    struct InputCheck {
        bool (*check_func)(PlayerNum, float*);
        DrumType drum_type;
        Side side;
        const std::string* sound;
    };

    const InputCheck input_checks[] = {InputCheck{is_l_don_pressed, DrumType::DON, Side::LEFT, &don_hitsound},
                                       InputCheck{is_r_don_pressed, DrumType::DON, Side::RIGHT, &don_hitsound},
                                       InputCheck{is_l_kat_pressed, DrumType::KAT, Side::LEFT, &kat_hitsound},
                                       InputCheck{is_r_kat_pressed, DrumType::KAT, Side::RIGHT, &kat_hitsound}};

    for (const auto& input : input_checks) {

        float strength = 1.0f;
        while (input.check_func(input_player, &strength)) {
            spawn_hit_effects(input.drum_type, input.side);
            if (!platform_drum_sound_started(player_num, input.drum_type == DrumType::DON)) {
                audio.play_player_sound(*input.sound, player_num, VolumePreset::HITSOUND, strength);
            }
            InputLogType log_type;
            if (input.drum_type == DrumType::DON) {
                log_type = input.side == Side::LEFT ? InputLogType::DON_L : InputLogType::DON_R;
            } else {
                log_type = input.side == Side::LEFT ? InputLogType::KAT_L : InputLogType::KAT_R;
            }
            input_log.emplace_back(ms_from_start, log_type);
            check_note(ms_from_start, input.drum_type, current_ms);
        }
    }
    platform_drum_live(input_player, player_num, don_hitsound, kat_hitsound);
}

void Player::draw_bar(double current_ms, float y, const Note& bar) {
    if (!bar.display) {
        return;
    }
    float x_position = get_position_x(bar, current_ms) + judge_x;
    float y_position = get_position_y(bar, current_ms) + judge_y + y;
    float angle;
    if (y_position != 0) {
        angle = std::atan2(bar.scroll_y, bar.scroll_x) * 180.0 / std::numbers::pi_v<float>;
    } else {
        angle = 0;
    }
    const float half_w = t_notes_0->x2[0] / 2.0f;
    const float half_h = t_notes_0->y2[0] / 2.0f;
    tex.draw_texture(t_notes_0, {.frame = bar.is_branch_start,
                                 .x = x_position + tex.get_skin_config(SC::GAME_MOJI_DRUMROLL)->x -
                                      (t_notes_9->width / 2.0f) + half_w,
                                 .y = y_position + tex.get_skin_config(SC::GAME_MOJI_DRUMROLL)->y + half_h,
                                 .origin = {half_w, half_h},
                                 .rotation = angle});
}

void Player::draw_drumroll(double current_ms, float y, const Note& head, int current_eighth, bool moji_pass) {
    const double y_ms = current_ms; // #SUDDEN only holds a note still horizontally
    if (head.sudden_appear_ms.has_value() && head.sudden_moving_ms.has_value()) {
        double appear_ms = head.hit_ms - head.sudden_appear_ms.value();
        double moving_start_ms = head.hit_ms - head.sudden_moving_ms.value();
        if (current_ms < appear_ms) {
            return;
        }
        current_ms = std::max(current_ms, moving_start_ms);
    }
    float start_position = get_position_x(head, current_ms);
    auto it = std::ranges::lower_bound(draw_note_buffer, head.index + 1, {}, &Note::index);
    while (it != draw_note_buffer.end() && it->type != NoteType::TAIL) {
        ++it;
    }

    if (it == draw_note_buffer.end()) {
        return; // tail not loaded yet
    }
    auto& tail = *it;
    bool is_big = head.type == NoteType::ROLL_HEAD_L;
    float end_position = get_position_x(tail, current_ms);
    float length = end_position - start_position;
    const auto color_channel = static_cast<unsigned char>(head.color.value());
    Color color = Color{255, color_channel, color_channel, 255};
    float y_pos = y + tex.get_skin_config(SC::GAME_NOTES)->y + get_position_y(head, y_ms) + judge_y;
    start_position += judge_x;
    end_position += judge_x;
    float moji_y = y + tex.get_skin_config(SC::GAME_MOJI)->y + get_position_y(head, y_ms) + judge_y;
    if (moji_pass) {
        tex.draw_texture(t_moji_drumroll_mid, {.x = start_position, .y = moji_y, .x2 = length});
        tex.draw_texture(t_moji, {.frame = head.moji, .x = start_position - (t_moji->width / 2.0f), .y = moji_y});
        tex.draw_texture(t_moji, {.frame = tail.moji, .x = end_position - (t_moji->width / 2.0f), .y = moji_y});
        return;
    }

    if (head.display) {
        tex.draw_texture(t_notes_8, {.color = color,
                                     .frame = is_big,
                                     .x = start_position,
                                     .y = y_pos,
                                     .x2 = length + tex.get_skin_config(SC::GAME_DRUMROLL_WIDTH_OFFSET)->width});
        if (is_big) {
            tex.draw_texture(t_drumroll_big_tail, {.color = color, .x = end_position, .y = y_pos});
        } else {
            tex.draw_texture(t_drumroll_tail, {.color = color, .x = end_position, .y = y_pos});
        }
        tex.draw_texture(
            note_tex_ids[static_cast<int>(head.type)],
            {.color = color, .frame = current_eighth % 2, .x = start_position - t_notes_9->width / 2.0f, .y = y_pos});
    }
}

void Player::draw_balloon(double current_ms, float y, const Note& head, int current_eighth, bool moji_pass) {
    float offset = tex.get_skin_config(SC::GAME_BALLOON_OFFSET)->x;
    const double y_ms = current_ms;
    if (head.sudden_appear_ms.has_value() && head.sudden_moving_ms.has_value()) {
        double appear_ms = head.hit_ms - head.sudden_appear_ms.value();
        double moving_start_ms = head.hit_ms - head.sudden_moving_ms.value();
        if (current_ms < appear_ms) {
            return;
        }
        current_ms = std::max(current_ms, moving_start_ms);
    }
    float start_position = get_position_x(head, current_ms);
    auto it = std::ranges::lower_bound(draw_note_buffer, head.index + 1, {}, &Note::index);
    while (it != draw_note_buffer.end() && it->type != NoteType::TAIL) {
        ++it;
    }

    if (it == draw_note_buffer.end()) {
        return; // tail not loaded yet
    }
    auto& tail = *it;
    float end_position = get_position_x(tail, current_ms);
    float pause_position = JudgePos::X + judge_x;
    float y_pos = y + tex.get_skin_config(SC::GAME_NOTES)->y + get_position_y(head, y_ms) + judge_y;
    float moji_y = y + tex.get_skin_config(SC::GAME_MOJI)->y + get_position_y(head, y_ms) + judge_y;
    start_position += judge_x;
    end_position += judge_x;
    float position;
    if (current_ms >= tail.hit_ms) {
        position = end_position;
    } else if (current_ms >= head.hit_ms) {
        position = pause_position;
    } else {
        position = start_position;
    }
    if (moji_pass) {
        tex.draw_texture(t_moji, {.frame = head.moji, .x = position - (t_moji->width / 2.0f), .y = moji_y});
        return;
    }
    if (head.display) {
        tex.draw_texture(note_tex_ids[static_cast<int>(head.type)],
                         {.frame = current_eighth % 2, .x = position - offset - t_notes_9->width / 2.0f, .y = y_pos});
        tex.draw_texture(t_notes_10, {.frame = current_eighth % 2,
                                      .x = position - offset + t_notes_10->width - t_notes_9->width / 2.0f,
                                      .y = y_pos});
    }
}

int Player::miss_arm_frame(double current_ms, const Note& note) const {
    auto judged = note_judgments.find(note.index);
    if (judged == note_judgments.end() || judged->second != Judgments::BAD) {
        return -1;
    }
    const double miss_window = (difficulty <= static_cast<int>(Difficulty::NORMAL)) ? Timing::BAD_EASY : Timing::BAD;
    const double t = current_ms - (note.hit_ms + miss_window);
    return t < 33 ? 0 : t < 67 ? 1 : 2;
}

void Player::set_rare_notes(std::vector<std::string> keys, int count, uint64_t seed) {
    rare_keys = std::move(keys);
    rare_notes.clear();
    rare_hit_mask = 0;
    if (rare_keys.empty() || count <= 0 || draw_note_list.empty()) {
        return;
    }
    auto [first, last] = std::ranges::minmax(draw_note_list, {}, &Note::hit_ms);
    const double lo = first.hit_ms + (last.hit_ms - first.hit_ms) * 0.1;
    const double hi = first.hit_ms + (last.hit_ms - first.hit_ms) * 0.9;
    std::vector<long long> dons;
    for (const Note& note : draw_note_list) {
        if (note.type == NoteType::DON && note.hit_ms >= lo && note.hit_ms <= hi) {
            dons.push_back(std::llround(note.hit_ms));
        }
    }
    std::ranges::sort(dons);
    dons.erase(std::ranges::unique(dons).begin(), dons.end());
    std::vector<long long> picked;
    std::ranges::sample(dons, std::back_inserter(picked), count, std::mt19937_64(seed));
    for (size_t i = 0; i < picked.size(); ++i) {
        rare_notes[picked[i]] = static_cast<int>(i);
    }
}

void Player::draw_synchro(double current_ms, const Note& note, float cx, float cy, int current_eighth) {
    const SynchroArt& art = (*synchro_art)[note.type == NoteType::KAT_L];
    const float s = tex.screen_scale;

    auto draw_at = [&](TextureObject* t, float dx, float dy, Mirror mirror, double fade) {
        tex.draw_texture(t, {.mirror = mirror,
                             .x = cx + dx * s - t->x[0] - t->x2[0] / 2.0f,
                             .y = cy + dy * s - t->y[0] - t->y2[0] / 2.0f,
                             .fade = fade});
    };
    const double t = std::fmod(current_ms, 666.67) / 333.33;
    const float phase = static_cast<float>(t < 1 ? t : 2 - t);
    draw_at(art.glow, 0, 0, Mirror::NONE, 0.6 + 0.4 * phase);

    const int miss = miss_arm_frame(current_ms, note);
    const Mirror mirror = is_2p ? Mirror::VERTICAL : Mirror::NONE;
    const float anchor = is_2p ? -53.0f : 54.0f;
    if (miss >= 0) {
        static constexpr float MISS_X[3][2] = {{-16, 16}, {-3, 30}, {2.35f, 39.35f}};
        draw_at(art.arm[miss], MISS_X[miss][0], anchor, mirror, 1.0);
        draw_at(art.arm[miss], MISS_X[miss][1], anchor, mirror, 1.0);
    } else {
        const float swing = 33.0f * phase;
        const float left = is_2p ? -53.0f - (12.0f - swing) : 54.0f - 21.0f + swing;
        const float right = is_2p ? -53.0f - (-21.0f + swing) : 54.0f + 12.0f - swing;
        draw_at(art.arm[0], -16, left, mirror, 1.0);
        draw_at(art.arm[0], 16, right, mirror, 1.0);
    }
    draw_at(art.face[miss >= 0 ? 1 : current_eighth % 2], 0, 0, Mirror::NONE, 1.0);
}

void Player::draw_tetunagi(double current_ms, const Note& note, float x, float y, int current_eighth) {
    const int miss = miss_arm_frame(current_ms, note);
    const bool missed = miss >= 0;
    int arm_frame = 0;
    float lx = 15, rx = 53, ly, ry;
    if (missed) {
        arm_frame = miss;
        static constexpr float MISS_X[] = {15, 28, 32};
        static constexpr float MISS_Y[] = {74, 78, 74};
        lx = MISS_X[arm_frame];
        rx = lx + (arm_frame == 0 ? 38 : 40);
        ly = ry = MISS_Y[arm_frame];
    } else {
        const double t = std::fmod(current_ms, 666.67) / 333.33;
        const float swing = 32.0f * static_cast<float>(t < 1 ? t : 2 - t);
        ly = 58 + swing;
        ry = 90 - swing;
    }
    const Mirror mirror = is_2p ? Mirror::VERTICAL : Mirror::NONE;
    if (is_2p) { // 2P entry: flipped above the note, the two arms swing in swapped phase
        std::tie(ly, ry) = std::pair(41 - ry, 41 - ly);
    }
    tex.draw_texture(t_tetunagi_arm, {.frame = arm_frame, .mirror = mirror, .x = x + lx, .y = y + ly});
    tex.draw_texture(t_tetunagi_arm, {.frame = arm_frame, .mirror = mirror, .x = x + rx, .y = y + ry});
    tex.draw_texture(t_tetunagi[note.type == NoteType::KAT_L],
                     {.frame = missed ? 2 : current_eighth % 2, .center = true, .x = x, .y = y});
}

void Player::draw_kusudama_stars(double current_ms, float cx, float cy) {
    static constexpr float CORNER[4][2] = {{-46, -46}, {-46, 48}, {48, -46}, {48, 48}};
    const float half = t_kusudama_star->width / 2.0f;
    for (int i = 0; i < 4; i++) {
        const double t = std::fmod(current_ms, 1000.0) - (i * 166.67);
        if (t < 0 || t >= 500) {
            continue;
        }
        const float p = static_cast<float>(std::fmod(t, 250.0) / 250.0);
        const bool fading = t >= 250;
        const float scale = fading ? 0.827f + (0.373f * p) : 0.2f + (0.6f * p);
        const float alpha = fading ? 0.934f * (1 - p) : p;
        tex.draw_texture(t_kusudama_star, {.scale = scale,
                                           .center = true,
                                           .x = cx + CORNER[i][0] - half,
                                           .y = cy + CORNER[i][1] - half,
                                           .fade = alpha});
    }
}

void Player::draw_notes(double current_ms, float y) {
    current_ms += visual_offset;
    for (auto& barline : std::views::reverse(barlines)) {
        draw_bar(current_ms, y, barline);
    }

    if (draw_note_buffer.empty()) {
        return;
    }

    double eighth_in_ms = (bpm == 0) ? 0 : (60000.0 * 4.0 / bpm) / 8.0;
    int current_eighth = 0;
    if (combo >= 50 && eighth_in_ms != 0) {
        current_eighth = static_cast<int>(current_ms / eighth_in_ms);
    }

    auto skip_note = [&](const Note& note) {
        // only the balloon being hit: after a pop the counter plays on while other_notes[0] is already the next balloon
        if (is_balloon && balloon_counter.has_value() && note.type == NoteType::BALLOON_HEAD && !other_notes.empty() &&
            note.index == other_notes[0].index) {
            return true;
        }
        if (kusudama_owner()->kusudama_counter.has_value() && note.type == NoteType::KUSUDAMA && !other_notes.empty() &&
            note.index == other_notes[0].index) {
            return true;
        }
        return note.type == NoteType::TAIL;
    };

    auto note_position = [&](const Note& note) -> std::optional<std::pair<float, float>> {
        float x_position;
        if (note.sudden_appear_ms.has_value() && note.sudden_moving_ms.has_value()) {
            double appear_ms = note.hit_ms - note.sudden_appear_ms.value();
            double moving_start_ms = note.hit_ms - note.sudden_moving_ms.value();

            if (current_ms < appear_ms) {
                return std::nullopt;
            }

            double effective_ms = (current_ms < moving_start_ms) ? moving_start_ms : current_ms;

            x_position = get_position_x(note, effective_ms);
        } else {
            x_position = get_position_x(note, current_ms);
        }
        const float y_position = get_position_y(note, current_ms);
        return std::make_pair(x_position + judge_x, y_position + judge_y + y);
    };

    struct VisibleNote {
        Note* note;
        std::pair<float, float> position;
    };
    static thread_local std::vector<VisibleNote> visible_notes;
    visible_notes.clear();
    for (auto& note : std::views::reverse(draw_note_buffer)) {
        if (skip_note(note)) {
            continue;
        }
        auto pos = note_position(note);
        if (!pos) {
            continue;
        }
        visible_notes.push_back({&note, *pos});
    }

    for (const auto& visible : visible_notes) {
        const Note& note = *visible.note;
        const auto* pos = &visible.position;
        if (note.color.has_value()) {
            draw_drumroll(current_ms, y, note, current_eighth, false);
        } else if (note.type == NoteType::BALLOON_HEAD) {
            draw_balloon(current_ms, y, note, current_eighth, false);
        } else if (int rare = note.display ? rare_order(note) : -1; rare >= 0) {
            TextureObject* t = tex.get_texture(rare_keys[rare % rare_keys.size()]);
            int frames = 1;
            if (auto* framed = dynamic_cast<FramedTexture*>(t)) {
                frames = std::max(1, framed->frame_count());
            }
            tex.draw_texture(t, {.frame = static_cast<int>(current_ms / 150.0) % frames,
                                 .center = true,
                                 .x = pos->first - (t_notes_9->width / 2.0f),
                                 .y = pos->second + tex.get_skin_config(SC::GAME_NOTES)->y});
        } else if (note.display && synchro(note)) {
            draw_synchro(current_ms, note, pos->first,
                         pos->second + tex.get_skin_config(SC::GAME_NOTES)->y + t_notes_9->height / 2.0f,
                         current_eighth);
        } else if (note.display && t_tetunagi_arm && linked(note)) {
            draw_tetunagi(current_ms, note, pos->first - (t_notes_9->width / 2.0f),
                          pos->second + tex.get_skin_config(SC::GAME_NOTES)->y, current_eighth);
        } else if (note.display) {
            tex.draw_texture(note_tex_ids[static_cast<int>(note.type)],
                             {.frame = current_eighth % 2,
                              .center = true,
                              .x = pos->first - (t_notes_9->width / 2.0f),
                              .y = pos->second + tex.get_skin_config(SC::GAME_NOTES)->y});
            if (note.type == NoteType::KUSUDAMA && t_kusudama_star) {
                draw_kusudama_stars(current_ms, pos->first,
                                    pos->second + tex.get_skin_config(SC::GAME_NOTES)->y + t_notes_9->height / 2.0f);
            }
        }
    }

    for (const auto& visible : visible_notes) {
        const Note& note = *visible.note;
        const auto* pos = &visible.position;

        if (note.color.has_value()) {
            draw_drumroll(current_ms, y, note, current_eighth, true);
        } else if (note.type == NoteType::BALLOON_HEAD) {
            draw_balloon(current_ms, y, note, current_eighth, true);
        } else if (note.type != NoteType::BOMB) {
            tex.draw_texture(t_moji, {.frame = note.moji,
                                      .x = pos->first - (t_moji->width / 2.0f),
                                      .y = tex.get_skin_config(SC::GAME_MOJI)->y + pos->second});
        }
    }
}

void Player::draw_song_timer(double current_ms, float y) {
    float progress = end_time > 0 ? current_ms / end_time : 0.0f;
    float width = tex.get_skin_config(SC::GAME_SONG_TIMER)->width * std::max(std::min(progress, 1.0f), 0.0f);
    draw_rectangle(tex.get_skin_config(SC::GAME_SONG_TIMER)->x, y + tex.get_skin_config(SC::GAME_SONG_TIMER)->y, width,
                   tex.get_skin_config(SC::GAME_SONG_TIMER)->height, Color(0, 255, 158, 255));
    tex.draw_texture(t_timer, {.y = y});
}

void Player::draw_modifiers(float y) {
    auto icon_y = [&](TextureObject* id) {
        if (!is_2p) {
            return y;
        }
        float cover_h = t_lane_score_cover->y2[0];
        float json_y = id->y[0];
        float icon_h = id->y2[0];
        return y + tex.get_skin_config(SC::GAME_SCORE_COUNTER_2P_Y_OFFSET)->y + cover_h - icon_h - 2.0f * json_y;
    };

    // t_badges/t_mod_shinuchi are resolved once in init_player_textures() (modifiers
    // and score_method are fixed for this Player's lifetime).
    const std::vector<TextureObject*>& badges = t_badges;

    const SkinInfo* grid = tex.get_skin_config(SC::MOD_BADGE_GRID);
    if (grid && grid->width > 0) {
        // Sequential slots on the skin's grid (columns in font_size, default 3).
        const int cols = grid->font_size > 0 ? grid->font_size : 3;
        int slot = 0;
        for (TextureObject* id : badges) {
            const float gx = grid->x + (slot % cols) * grid->width;
            const float gy = grid->y + (slot / cols) * grid->height;
            float by = y + gy;
            if (is_2p) {
                float cover_h = t_lane_score_cover->y2[0];
                float icon_h = id->y2[0];
                by = y + tex.get_skin_config(SC::GAME_SCORE_COUNTER_2P_Y_OFFSET)->y + cover_h - icon_h - 2.0f * gy;
            }
            tex.draw_texture(id, {.x = gx - id->x[0], .y = by - id->y[0]});
            slot++;
        }
        if (score_method == ScoreMethod::SHINUCHI && t_mod_shinuchi) {
            tex.draw_texture(t_mod_shinuchi, {.y = icon_y(t_mod_shinuchi)});
        }
        return;
    }

    if (score_method == ScoreMethod::SHINUCHI && t_mod_shinuchi) {
        tex.draw_texture(t_mod_shinuchi, {.y = icon_y(t_mod_shinuchi)});
    }
    for (TextureObject* id : badges) {
        tex.draw_texture(id, {.y = icon_y(id)});
    }
}

void Player::place_chara_on_stage(float x, float y) {
    stage_chara = {x, y};
    chara->use_default_pose(is_2p);
}

void Player::draw_stage_chara(float scale) {
    if (stage_chara) {
        // one model serves both places and the balloon's Don is never mirrored: while it shows, the stage's AI is
        // turned the other way instead, so it still faces the player
        const bool at_balloon = is_2p && chara_at_balloon();
        const Chara3DConfig pose{};
        chara->set_mirror(is_2p && !at_balloon);
        chara->set_rotation(pose.rot_x, at_balloon ? -pose.rot_y : pose.rot_y, pose.rot_z);
        chara->draw(stage_chara->first, stage_chara->second, scale);
    }
}

void Player::hide_puchi() {
    chara->set_puchi(0);
}

void Player::draw_arcs() {
    for (NoteArc& anim : draw_arc_list) {
        anim.draw(arc_y);
    }
}

// a popped counter outlives is_balloon while it fades, before the success anim starts
bool Player::chara_at_balloon() const {
    return balloon_counter.has_value() || chara->is_balloon_result() || (is_balloon && !balloon_idle);
}

void Player::draw_lane_cover(float y) {
    if (!stage_chara && !chara_at_balloon() && !kusudama_chara_pos()) {
        chara->set_mirror(false); // the kusudama turns the 2P character around
        if (is_2p) {
            auto [cx, cy] = tex.chara_xy("game_p2");
            chara->draw(cx, y + cy, tex.chara_scale("game_p2"));
        } else {
            auto [cx, cy] = tex.chara_xy("game_p1");
            chara->draw(cx, y + cy, tex.chara_scale("game_p1"));
        }
    }
    tex.draw_texture(lane_cover_tex_id, {.y = y});
    if (is_dan) {
        tex.draw_texture(t_dan_lane_cover, {.y = y});
    }
}

void Player::use_lane_cover(const std::string& name) {
    if (tex.has_texture("lane/" + name)) {
        lane_cover_tex_id = tex.get_texture("lane/" + name);
    }
}

void Player::use_ai_lane(bool show_name) {
    ai_lane = true;
    show_lane_name = show_name;
    if (tex.has_texture("lane/ai_lane_cover")) {
        lane_cover_tex_id = tex.get_texture("lane/ai_lane_cover");
    }
}

// Hit error bar: the width is the bad window either side of a perfect hit
void Player::draw_offset_bar() const {
    if (!global_data.config->general.offset_bar || modifiers.auto_play) {
        return;
    }
    const bool easy = difficulty <= 1;
    const float good = easy ? Timing::GOOD_EASY : Timing::GOOD;
    const float ok = easy ? Timing::OK_EASY : Timing::OK;
    const float bad = easy ? Timing::BAD_EASY : Timing::BAD;
    static constexpr Color GOOD_COLOR{80, 200, 255, 255}, OK_COLOR{100, 220, 60, 255}, BAD_COLOR{220, 170, 70, 255};

    const float s = tex.screen_scale;
    const float half = 180.0f * s;
    const float mid_x = tex.screen_width * (is_2p ? 0.8f : 0.5f);
    const float mid_y = tex.screen_height - 24.0f * s;
    const auto span = [&](float window, float height, Color color) {
        const float w = half * window / bad;
        draw_rectangle(Rect{mid_x - w, mid_y - height / 2.0f, w * 2.0f, height}, color);
    };
    const auto mark = [&](double offset_ms, float top, float height, Color color) {
        const float x = mid_x + half * static_cast<float>(std::clamp(offset_ms / bad, -1.0, 1.0));
        draw_rectangle(Rect{x - 1.5f * s, top, 3.0f * s, height}, color);
    };

    draw_rectangle(Rect{mid_x - half - 4.0f * s, mid_y - 16.0f * s, half * 2.0f + 8.0f * s, 32.0f * s},
                   fade(Color::BLACK, 0.5f));
    span(bad, 6.0f * s, BAD_COLOR);
    span(ok, 6.0f * s, OK_COLOR);
    span(good, 6.0f * s, GOOD_COLOR);
    mark(0.0, mid_y - 14.0f * s, 28.0f * s, Color::WHITE);

    if (recent_hit_offsets.empty()) {
        return;
    }
    static constexpr double FADE_MS = 4000.0;
    double sum = 0.0;
    for (const HitOffset& hit : recent_hit_offsets) {
        sum += hit.offset_ms;
        const double alpha = 1.0 - (get_frame_ms() - hit.hit_at_ms) / FADE_MS;
        if (alpha <= 0.0) {
            continue;
        }
        const double distance = std::abs(hit.offset_ms);
        const Color color = distance <= good ? GOOD_COLOR : distance <= ok ? OK_COLOR : BAD_COLOR;
        mark(hit.offset_ms, mid_y - 11.0f * s, 22.0f * s, fade(color, static_cast<float>(alpha)));
    }
    // average of the recent hits
    mark(sum / static_cast<double>(recent_hit_offsets.size()), mid_y - 22.0f * s, 7.0f * s, Color::WHITE);
}

void Player::draw_overlays(float y) {
    tex.draw_texture(t_drum, {.y = y});
    if (ending_anim.has_value() && !hide_ending_anim) {
        if (ending_background && ending_background->wants_draw_ending()) {
            ending_background->draw_ending(player_num);
        } else {
            ending_anim->draw();
        }
    }

    for (auto& anim : draw_drum_hit_list) {
        anim->draw(y);
    }
    arc_y = y;
    if (!hide_gauge) { // otherwise above the screen's gauge
        draw_arcs();
    }
    for (GaugeHitEffect& anim : gauge_hit_effect) {
        anim.draw(y);
    }
    if (!hide_score_counter) {
        score_counter.draw(y);
    }

    combo_display.draw(y);
    if (combo_announce.has_value()) {
        combo_announce->draw(y + (tex.get_skin_config(SC::GAME_COMBO_ANNOUNCE_P2_Y_OFFSET)->y * is_2p));
    }
    if (show_lane_badges) {
        tex.draw_texture(lane_icon_tex_id, {.y = y, .index = is_2p});
    }
    int frame = is_dan ? 6 : difficulty;
    int index = is_dan ? 0 : is_2p;
    if (lane_mark) {
        tex.draw_texture(lane_mark, {.y = y});
    } else if (!ai_lane) {
        tex.draw_texture(t_lane_difficulty, {.frame = frame, .y = y, .index = index});
        draw_lane_course_name(frame, index, y);
    }
    if (show_lane_badges) {
        draw_modifiers(y);
    }
    if (!hide_score_counter) {
        score_counter.draw_best(y);
    }
    if (judge_counter.has_value()) {
        judge_counter->draw();
    }
    draw_offset_bar();

    if (show_lane_name && modifiers.auto_play) {
        tex.draw_texture(t_auto_icon, {.y = y, .index = is_2p});
    } else if (show_lane_name) {
        if (is_2p) {
            auto [nx, ny] = tex.nameplate_xy("game_p2");
            nameplate.draw(nx, y + ny);
        } else {
            auto [nx, ny] = tex.nameplate_xy("game_p1");
            nameplate.draw(nx, y + ny);
        }
    }
    if (chara_at_balloon() && !kusudama_chara_pos()) {
        float rig_2p_y = 0.0f;
        if (is_2p) {
            if (const SkinInfo* p2 = tex.get_skin_config(SC::GAME_BALLOON_COUNTER_2P_OFFSET)) {
                rig_2p_y = p2->y;
            }
        }
        auto [cx, cy] = tex.chara_xy("game_balloon");
        if (stage_chara) { // back from the stage's facing
            const Chara3DConfig& cfg = tex.chara_3d_config;
            chara->set_rotation(cfg.rot_x, cfg.rot_y, cfg.rot_z);
        }
        chara->draw(cx, y + cy + rig_2p_y, tex.chara_scale("game_balloon"), stage_chara.has_value());
    }

    if (drumroll_counter.has_value()) {
        drumroll_counter->draw(y + (tex.get_skin_config(SC::GAME_COMBO_ANNOUNCE_P2_Y_OFFSET)->y * is_2p));
    }
    if (balloon_counter.has_value()) {
        balloon_counter->draw(y);
    }
    if (papamama_popup.has_value()) {
        papamama_popup->draw();
    }
    if (kusudama_counter.has_value() && kusudama_partner == nullptr) { // shared ones: GameScreen::draw_players
        draw_kusudama();
    }
    // Practice mode draws the lyric itself, after the large drums, so it is not hidden.
    if (!practice_lyric) {
        draw_lyric(y);
    }
}

void Player::draw_lyric(float y) {
    (void)y;
    if (!current_lyric) {
        return;
    }
    const SkinInfo* lyric_cfg = tex.get_skin_config(SC::LYRIC);
    float lyric_y = (lyric_cfg && lyric_cfg->y > 0)
                        ? lyric_cfg->y
                        : static_cast<float>(tex.screen_height - static_cast<int>(current_lyric->height * 1.5));
    current_lyric->draw({.x = (tex.screen_width / 2) - current_lyric->width / 2, .y = lyric_y});
}

void Player::seek_to(double resume_time) {
    don_notes.clear();
    kat_notes.clear();
    other_notes.clear();
    bomb_notes.clear();
    draw_note_list.clear();
    draw_note_buffer.clear();
    barlines.clear();
    timeline_buffer.clear();
    last_jpos_key = {-1e300, -1};
    draw_judge_list.clear();
    draw_drum_hit_list.clear();
    draw_arc_list.clear();
    gauge_hit_effect.clear();
    lane_hit_effect.reset();
    gogo_time.reset();
    fireworks.reset();
    drumroll_counter.reset();
    balloon_counter.reset();
    kusudama_counter.reset();
    kusu_anim = false;
    on_demand_state_anim.reset();
    combo_announce.reset();
    is_drumroll = false;
    is_balloon = false;
    curr_drumroll_count = 0;
    curr_balloon_count = 0;
    kusudama_shared_hits = 0;

    current_lyric.reset();
    judge_x = 0;
    judge_y = 0;
    is_gogo_time = false;
    if (!is_2p) {
        camera_eases.clear();
        global_data.camera = CameraConfig();
    }

    reset_chart();
    seek_judge(resume_time);

    while (!timeline.empty() && timeline.front().start_time <= resume_time) {
        timeline_buffer.push_back(timeline.front());
        timeline.pop_front();
        handle_timeline_entry(resume_time, std::ssize(timeline_buffer) - 1);
    }

    const double boundary_eps = 1.0;
    std::erase_if(draw_note_list,
                  [resume_time, boundary_eps](const Note& n) { return n.hit_ms < resume_time - boundary_eps; });
}
