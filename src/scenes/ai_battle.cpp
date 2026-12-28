#include "ai_battle.h"

#include <algorithm>
#include <array>
#include <memory>

#include "../libs/file/scores.h"
#include "../libs/input/input.h"

// rolled on song select, used by the game; the match tally is read by the section result board
static double ai_condition = 0.95;
static constexpr int AI_BEST_TIER = 4;
static constexpr double AI_CHEER_WAIT_MS = 2500.0;
static constexpr double AI_CHEER_MS = 1000.0;
static AIMatchResult ai_match;

void AISongSelectScreen::play_call_voice() {
    audio.stop_sound("voice_enter");
    const bool kadai = status.answered && status.rank == AI_ASSIGNED_RANK;
    audio.play_sound(kadai ? "ai_select_vo_kadai" : "ai_select_vo_call", VolumePreset::VOICE);
}

void AISongSelectScreen::start_ai_idle() {
    start_song_select_idle(*ai_chara);
    static constexpr std::array MOODS = {AnimIndex::DON_RESULT_PERCIOUS_LOOP, AnimIndex::DON_RESULT_FAILURE_LOOP,
                                         AnimIndex::DON_RESULT_CLEAR_LOOP, AnimIndex::DON_BALLOON_LOOP,
                                         AnimIndex::DON_SELECT_LOOP};
    ai_chara->set_anim(MOODS[ai_condition_tier(ai_condition)]);
    ai_cheer_ms = get_current_ms() + AI_CHEER_WAIT_MS;
}

std::span<const std::string> AISongSelectScreen::other_mode_folders() const {
    static const std::vector<std::string> folders = {"battle_story", "enso_battle", "ai_intro"};
    return std::span(folders).first(wants_intro ? 2 : 3);
}

void AISongSelectScreen::on_screen_start() {
    const std::string code = get_player_id(global_data.player_num);
    status = code.empty() ? AIBattleStatus{} : network.fetch_ai_battle_status(code);
    wants_intro = script_manager.has_lua_script("ai_intro") &&
                  scores_manager.first_visit(get_player_id(global_data.player_num), "ai_intro_seen");
    global_data.hold_genre_voice = wants_intro;
    SongSelectScreen::on_screen_start();
    PlayerData ai_data;
    ai_data.chara_cos_index = AI_COSTUME;
    ai_chara = make_chara_from_player_data(&ai_data, global_data.player_num == PlayerNum::P1);
    ai_condition = ai_roll_condition();
    start_ai_idle();
    picker.reset();
    picker.support_menu()->set_status(status);
    if (wants_intro) {
        intro = std::make_unique<StoryScript>("AIIntro", "ai_intro");
        if (intro->unavailable()) {
            intro.reset();
        } else {
            audio.stop_sound("bgm");
            audio.stop_sound("voice_enter");
        }
    }
    if (!intro) {
        play_call_voice();
    }
    global_data.hold_genre_voice = intro != nullptr;
}

Screens AISongSelectScreen::on_screen_end(Screens next_screen) {
    picker.clear();
    intro.reset();
    global_data.hold_genre_voice = false;
    ai_chara.reset();
    return SongSelectScreen::on_screen_end(next_screen);
}

std::optional<Screens> AISongSelectScreen::update() {
    if (!intro) {
        auto next = SongSelectScreen::update();
        if (ai_chara) {
            const double now = get_current_ms();
            if (ai_condition_tier(ai_condition) == AI_BEST_TIER && !player->difficulty_decided() &&
                now >= ai_cheer_ms) {
                ai_chara->set_anim(AnimIndex::DON_FULL_COMBO);
                ai_cheer_ms = now + AI_CHEER_MS + AI_CHEER_WAIT_MS;
            }
            ai_chara->update(now);
        }
        return next;
    }
    if (auto next = Screen::update()) {
        return next;
    }
    const double current_ms = get_current_ms();
    poll_touch_drum_taps();
    if (menu_left_pressed()) {
        intro->input(StoryScript::LEFT);
    } else if (menu_right_pressed()) {
        intro->input(StoryScript::RIGHT);
    } else if (menu_confirm_pressed()) {
        intro->input(StoryScript::DECIDE);
    }
    intro->advance_when_idle(current_ms);
    intro->update(current_ms);
    allnet_indicator.update(current_ms);
    if (intro->is_done()) {
        intro.reset();
        global_data.hold_genre_voice = false;
        audio.play_sound("bgm", VolumePreset::MUSIC);
        play_call_voice();
        restart_select_timer(current_ms);
    }
    return std::nullopt;
}

void AISongSelectScreen::draw() {
    if (intro) {
        intro->draw();
        allnet_indicator.draw();
        return;
    }
    SongSelectScreen::draw();
}

void AISongSelectScreen::handle_input_selecting() {
    if (picker.handle_input()) {
        return;
    }
    SongSelectScreen::handle_input_selecting();
    picker.open_if_decided(picker.hovered_course(state, *player), *player, diff_select_timer, get_current_ms());
}

std::optional<Screens> AISongSelectScreen::on_download_failed() {
    picker.reset();
    start_ai_idle();
    return SongSelectScreen::on_download_failed();
}

void AISongSelectScreen::select_song(SongBox* song) {
    if (picker.blocks_select()) {
        return;
    }
    SongSelectScreen::select_song(song);
    player->play_motion(AnimIndex::DON_BALLOON_LOOP);
    ai_chara->set_anim(AnimIndex::DON_BALLOON_LOOP);
    const auto human = static_cast<int>(global_data.player_num);
    global_data.session_data[human].subdiff = picker.subdiff();
    global_data.session_data[human].ai_assigned = song->collection == AI_ASSIGNED_COLLECTION;
    audio.play_sound("ai_select_vo_begin", VolumePreset::VOICE);
}

void AISongSelectScreen::draw_overlays() {
    if (ai_chara) {
        const char* seat = global_data.player_num == PlayerNum::P1 ? "song_select_2p" : "song_select_1p";
        auto [chara_x, chara_y] = tex.chara_xy(seat);
        ai_chara->draw(chara_x, chara_y, tex.chara_scale(seat));
    }
    picker.draw(get_current_ms(), picker.hovered_course(state, *player),
                dynamic_cast<SongBox*>(navigator.get_current_item()), static_cast<int>(global_data.player_num),
                ai_condition_tier(ai_condition));
    SongSelectScreen::draw_overlays();
}

Modifiers AIGameScreen::get_player_modifiers(PlayerNum pn) {
    Modifiers modifiers = SectionBattleGame::get_player_modifiers(pn);
    if (pn != global_data.player_num) {
        modifiers.auto_play = true;
    }
    return modifiers;
}

void AIGameScreen::start_match() {
    ai_hits_seen = 0;
    ai_match = {};
    roll_echo.clear();
    human()->on_roll_hit = [this](DrumType type) { roll_echo.push_back(type); };
    opponent()->mirrors_rolls = true;
    brain = AIBrain{.condition = ai_condition};
    opponent()->use_costume(AI_COSTUME);
    opponent()->autoplay_judge = [this](const Note&) {
        return ai_pick_judgment(brain.rates(player_total), std::uniform_real_distribution<double>(0.0, 1.0)(rng));
    };
}

void AIGameScreen::on_screen_start() {
    if (global_data.mode_switch) {
        ai_condition = ai_roll_condition();
    }
    SectionBattleGame::on_screen_start();
}

void AIGameScreen::on_match_over() {
    spdlog::info("AI battle over: player won {} of {} sections", sections_won, section_count);
    record_match(global_data.session_data[static_cast<int>(global_data.player_num)]);
}

void AIGameScreen::record_match(const SessionData& session) {
    AIMatchResult& match = ai_match;
    match.sections.clear();
    for (int section = 0; section < section_count; ++section) {
        const AITally& tally = tallies[SELF][section];
        const bool won = section_won[section];
        match.sections.push_back({tally.good, tally.ok, tally.bad, tally.drumroll, won});
    }
    match.won = sections_won * 2 > section_count;
    match.saves = !human()->is_auto_play() && !human()->is_replay() && !skipped && !pause_used && session.subdiff == 0;
    const auto& courses = parser->metadata.course_data;
    const auto course = courses.find(session.selected_difficulty);
    match.stars = std::clamp(course == courses.end() ? 1 : static_cast<int>(course->second.level), 1, 10);
    network.reset_ai_battle();
    if (!match.saves) {
        return;
    }
    scores_manager.save_ai_section_wins(session.song_hash, session.selected_difficulty,
                                        get_player_id(global_data.player_num), sections_won, section_count);
    const std::string code = get_player_id(global_data.player_num);
    if (code.empty()) {
        return;
    }
    std::string sections;
    for (const AISectionTally& s : match.sections) {
        sections += fmt::format("{}{}:{}:{}:{}:{}", sections.empty() ? "" : ",", s.good, s.ok, s.bad, s.drumroll,
                                s.won ? 1 : 0);
    }
    network.submit_ai_battle(code, session.song_hash, session.selected_difficulty, match.stars, match.won,
                             session.ai_assigned, sections);
}

// a skin whose overlay has handle_skip offers the skip: read from the AI's unplayed lane, as in a solo play
void AIGameScreen::update_opponent() {
    for (const DrumType type : roll_echo) {
        opponent()->mirror_roll_hit(type, get_current_ms());
    }
    roll_echo.clear();
    if (!overlay_active() || !overlay->wants_skip()) {
        return;
    }
    if (skip_lane == PlayerNum::ALL && !skipped && human()->is_skip_enabled()) {
        skip_lane = global_data.player_num == PlayerNum::P1 ? PlayerNum::P2 : PlayerNum::P1;
    }
    const size_t ai_hits = opponent()->input_log.size();
    skip_play_hits += ai_hits - ai_hits_seen; // only the player's own hits cancel a skip
    ai_hits_seen = ai_hits;
    update_skip();
    skip_text.reset();
    if (skip_lane != PlayerNum::ALL) {
        overlay->handle_skip(skip_count, SKIP_HITS, skipped);
    }
}

void AIResultScreen::on_screen_start() {
    ResultScreen::on_screen_start();
    allow_retry = false;
    board.reset();
    flow.reset();
    board_started = false;
    if (ai_match.sections.empty() || !script_manager.has_lua_script("ai_section_result")) {
        return;
    }
    audio.stop_sound("bgm");
    audio.load_screen_sounds("ai_section_result");
    board.emplace(ai_match);
    if (board->unavailable()) {
        board.reset();
        audio.play_sound("bgm", VolumePreset::MUSIC);
        return;
    }
    background.reset();
    for (auto& player : players) {
        player.hide_stage();
    }
}

Screens AIResultScreen::on_screen_end(Screens next_screen) {
    flow.reset();
    board.reset();
    ai_match = {};
    return ResultScreen::on_screen_end(next_screen);
}

double AIResultScreen::reveal_end_ms() {
    return board ? 0.0 : ResultScreen::reveal_end_ms();
}

static constexpr double AI_ANSWER_TIMEOUT_MS = 5000.0;

std::optional<Screens> AIResultScreen::update() {
    auto next = ResultScreen::update();
    if (next || !board || exiting()) {
        return next;
    }
    const double now = get_current_ms();
    board->update(now);
    if (!board_started) {
        const double revealed = ResultScreen::reveal_end_ms();
        if (revealed <= 0 || (network.ai_battle_pending() && now < revealed + AI_ANSWER_TIMEOUT_MS)) {
            return next;
        }
        board_started = true;
        // the board takes the drum from here; the first hit must not also count as a reveal skip
        skipped_time = skipped_time > 0 ? skipped_time : now;
        board->begin(network.ai_battle_progress());
        clear_input_buffers();
        clear_touch_pointer(); // a reveal skip tap is not a board hit
        return next;
    }
    // the base back-key check is gated on reveal_end_ms(), which is 0 while the board is up
    if (fade_out && check_key_pressed(global_data.config->keys.back_key)) {
        quitting = true;
        start_fade_out();
        audio.play_sound("don", VolumePreset::HITSOUND);
        return next;
    }
    poll_touch_drum_taps();
    const PlayerNum seat = global_data.player_num;
    const bool don = menu_confirm_pressed(seat);
    const bool kat = is_l_kat_pressed(seat) || is_r_kat_pressed(seat);
    if (flow) {
        flow->update(now);
        if (don && flow->input(AIRewardFlow::DON)) {
            audio.play_sound("don", VolumePreset::HITSOUND);
        } else if (kat && flow->input(AIRewardFlow::KATSU)) {
            audio.play_sound("kat", VolumePreset::HITSOUND);
        }
        if (flow->is_done()) {
            begin_exit();
        }
        return next;
    }
    if (don && board->decide()) {
        audio.play_sound("don", VolumePreset::HITSOUND);
    } else if (kat && board->toggle()) {
        audio.play_sound("kat", VolumePreset::HITSOUND);
    }
    if (board->is_done()) {
        const AIBattleProgress& progress = network.ai_battle_progress();
        if (progress.answered) {
            flow.emplace(progress);
        }
        if (!flow || flow->unavailable() || flow->is_done()) {
            flow.reset();
            begin_exit();
        }
        clear_input_buffers();
    }
    return next;
}

void AIResultScreen::draw() {
    if (!board) {
        ResultScreen::draw();
        return;
    }
    board->draw_background();
    draw_song_info();
    draw_players();
    board->draw();
    if (flow) {
        flow->draw();
    }
    draw_overlay();
}
