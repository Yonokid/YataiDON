#include "game.h"

#include <algorithm>
#include <cmath>
#include <random>

#include "../libs/file/filesystem.h"
#include "../libs/file/scores.h"
#include "../libs/file/script.h"
#include "../libs/gfx/text.h"
#include "../libs/input/input.h"
#include "../libs/math/animation.h"
#include "../libs/network/network.h"
#include "../libs/run_async.h"
#include "../libs/score_submission.h"

std::span<const std::string> GameScreen::skipped_texture_subsets() const {
    static const std::vector<std::string> skipped = {"ai_battle", "enso_battle", "battle_stage", "practice",
                                                     "dan_info",  "gauge_ai",    "gauge_dan",    "tutorial"};
    return skipped;
}

void GameScreen::on_screen_start() {
    Screen::on_screen_start();
    reset_playback();
    pause_menu.init_textures();
    start_delay = 1000.0f;
    JudgePos::X = tex.get_skin_config(SC::GAME_JUDGE_POS)->x;
    JudgePos::Y = tex.get_skin_config(SC::GAME_JUDGE_POS)->y;
    TJAParser::jpos_field_width = (tex.screen_width - JudgePos::X) / tex.screen_scale;
    SessionData& session_data = global_data.session_data[static_cast<int>(global_data.player_num)];
    const bool builtin = !builtin_chart().empty();
    if (!builtin && (session_data.selected_song.empty() || !exists(session_data.selected_song))) {
        auto songs = get_song_files(global_data.config->paths.tja_path);
        if (songs.empty()) {
            throw std::runtime_error("No songs found in tja_path, cannot load fallback song");
        }
        session_data.selected_song = songs.front();
        session_data.selected_difficulty = static_cast<int>(Difficulty::EASY);
        try {
            SongParser probe(session_data.selected_song, 0);
            auto& course_data = probe.metadata.course_data;
            if (!course_data.empty()) {
                session_data.selected_difficulty = course_data.rbegin()->first;
            }
        } catch (const std::exception& e) {
            spdlog::warn("Failed to probe difficulty for fallback song {}: {}", session_data.selected_song.string(),
                         e.what());
        }
        spdlog::info("GameScreen auto-loaded fallback song: {}", session_data.selected_song.string());
    }
    initialize_chart(session_data.selected_song);
    spdlog::info("Chart initialized for song: {}", session_data.selected_song.string());
    if (std::ranges::any_of(players, [](const auto& player) { return player->has_kusudama(); })) {
        tex.read_subset_now("kusudama");
    }

    for (const char* name :
         {"note_arc", "combo_announce", "kusudama_counter", "fail_animation", "fc_animation", "clear_animation"}) {
        script_manager.preload(name);
    }
    load_hitsounds();
    song_info = SongInfo(session_data.song_title, session_data.song_subtitle, parser->metadata.subtitle_full_display,
                         session_data.genre_index, global_data.credit.songs_played + 1, session_data.genre_label);
    result_transition = ResultTransition(scene_player_num());
    bpm = parser->metadata.bpm;
    scene_preset = parser->metadata.scene_preset;
    if (!has_own_stage()) {
        initialize_background();
    }
    transition.emplace(session_data.song_title, session_data.song_subtitle, true);
    if (!builtin && exists(session_data.selected_song.parent_path() / "Loading.png")) {
        transition->add_loading_graphic((session_data.selected_song.parent_path() / "Loading.png").string());
    }
    transition->start();

    init_skip();
    start_lead_in();

    global_data.mode_switch = false;
    platform_trim_heap();
}

Screens GameScreen::on_screen_end(Screens next_screen) {
    unload_song();
    pause_menu = PauseMenu();
    background.reset();
    transition.reset();
    skip_state = sol::table(); // never outlive the Lua state across a skin reload
    dan_state = sol::table();

    return Screen::on_screen_end(next_screen);
}

Modifiers GameScreen::get_player_modifiers(PlayerNum pn) {
    Modifiers m = player_data_to_modifiers(scores_manager.get_player_data(get_player_id(pn)).value_or(PlayerData{}));
    if (global_data.force_auto_play) {
        m.auto_play = true; // `--auto`
    }
    if (m.random > 0) {
        m.seed = std::random_device{}();
    }
    return m;
}

void GameScreen::load_hitsounds() {
    int neiro_p1 = scores_manager.get_player_data(get_player_id(PlayerNum::P1)).value_or(PlayerData{}).neiro_index;
    int neiro_p2 = scores_manager.get_player_data(get_player_id(PlayerNum::P2)).value_or(PlayerData{}).neiro_index;
    const auto load = [](int neiro, const char* file, const std::string& name) {
        if (audio.has_sound(name)) {
            audio.unload_sound(name);
        }
        if (neiro >= 0) {
            const fs::path path = resolve_skin_path(fs::path("Sounds/hit_sounds") / std::to_string(neiro) / file);
            audio.load_meanwhile([path, name] { audio.load_sound(path, name); });
        }
    };
    load(neiro_p1, "don.ogg", "hitsound_don_1p");
    load(neiro_p1, "ka.ogg", "hitsound_kat_1p");
    load(neiro_p2, "don.ogg", "hitsound_don_2p");
    load(neiro_p2, "ka.ogg", "hitsound_kat_2p");
    spdlog::info("Loaded ogg hit sounds for 1P and 2P");
}

void GameScreen::initialize_chart(const fs::path& song) {
    if (builtin_chart().empty()) {
        start_delay = (song.extension() == ".osu") ? 0 : start_delay;
        parser = SongParser(song, start_delay);
    } else {
        parser = SongParser::from_tja_text(builtin_chart(), start_delay);
    }
    initialize_song_movie();
    set_session_song_info(global_data.player_num);

    load_song_audio(AudioLoadMode::Async);

    create_players();
}

void GameScreen::initialize_song_movie() {
    movie.reset();
    if (global_data.config->video.song_videos && !parser->metadata.bgmovie.empty() &&
        VideoPlayer::can_play(parser->metadata.bgmovie) && fs::is_regular_file(parser->metadata.bgmovie)) {
        movie.emplace(parser->metadata.bgmovie, false);
        if (!movie->is_playable()) {
            movie.reset();
        }
    }
}

void GameScreen::initialize_background() {
    if (!movie.has_value()) {
        background.emplace(scene_player_num(), bpm, background_scene_preset());
        spdlog::info("Background initialized");
    } else {
        spdlog::info("Movie initialized");
    }
}

void GameScreen::set_session_song_info(PlayerNum player_num) {
    auto& session = global_data.session_data[static_cast<int>(player_num)];
    const auto& metadata = parser->metadata;
    const std::string& lang = global_data.config->general.language;

    session.song_title = localized_text(metadata.title, lang, LocalizedTextFallback::ENGLISH_OR_FIRST);
    session.song_subtitle = localized_text(metadata.subtitle, lang, LocalizedTextFallback::ENGLISH_OR_FIRST);
    session.song_subtitle_full_display = metadata.subtitle_full_display;
    const auto course = metadata.course_data.find(session.selected_difficulty);
    session.song_level = course != metadata.course_data.end() ? static_cast<int>(course->second.level) : 0;
}

void GameScreen::apply_personal_best(Player& player) {
    if (player.is_auto_play() || player.is_replay() || player.get_modifiers().subdiff != 0) {
        return;
    }
    const SessionData& sd = global_data.session_data[static_cast<int>(player.player_num)];
    try {
        const auto previous =
            scores_manager.get_score(sd.song_hash, sd.selected_difficulty, get_player_id(player.player_num));
        if (previous && previous->score > 0) {
            player.set_personal_best(previous->score);
        }
    } catch (const std::exception& e) {
        spdlog::error("GameScreen::apply_personal_best failed: {}", e.what());
    }
}

void GameScreen::create_players() {
    const auto player_index = static_cast<int>(global_data.player_num);
    const auto& replay = global_data.session_data[player_index].replay;
    players.push_back(std::make_unique<Player>(
        parser, global_data.player_num, global_data.session_data[player_index].selected_difficulty, false,
        replay ? replay->modifiers : get_player_modifiers(global_data.player_num)));
    players.back()->allow_papamama();

    if (replay) {
        InputLog typed_log;
        for (const auto& [ms, type] : replay->input_log) {
            typed_log.emplace_back(ms, static_cast<InputLogType>(type));
        }
        players.back()->load_replay(typed_log);
        players.back()->apply_replay_appearance(replay->player_data);
    }
    apply_personal_best(*players.back());
}

void GameScreen::load_song_audio(AudioLoadMode mode) {
    if (!fs::exists(parser->metadata.wave) || song_music || pending_song_load.valid()) {
        return;
    }

    fs::path wave = parser->metadata.wave;
    if (mode == AudioLoadMode::Async) {
        pending_song_load = run_async([wave] { return audio.load_sound(wave, "song"); });
    } else {
        song_music = audio.load_sound(wave, "song");
    }
}

void GameScreen::set_players_audio_end() {
    if (!song_music || song_music->empty()) {
        return;
    }
    double audio_end = audio.get_sound_time_length(*song_music) * 1000.0 + song_start_ms();
    for (auto& player : players) {
        player->set_audio_end(audio_end);
    }
}

void GameScreen::poll_pending_song() {
    if (!pending_song_load.valid() ||
        pending_song_load.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
        return;
    }

    std::string name = pending_song_load.get();
    if (name.empty()) {
        return;
    }
    song_music = name;

    if (!song_started) {
        set_players_audio_end();
    }

    if (song_started && !clock.is_paused()) {
        play_song_audio((clock.position() - audio_start_ms()) / 1000.0);
    }
}

void GameScreen::start_song(double chart_ms) {
    if (chart_ms >= audio_start_ms() && !song_started && !clock.is_paused()) {
        if (song_music) {
            play_song_audio(0.0);
            spdlog::info("Song started at {}", chart_ms);
        }
        if (movie.has_value()) {
            movie->start(chart_ms);
        }
        song_started = true;
    }
}

double GameScreen::song_start_ms() const {
    return parser->metadata.offset * 1000.0 + start_delay - global_data.config->general.audio_offset;
}

// The same for the mixer, which has to be ahead by the platform's lag
double GameScreen::audio_start_ms() const {
    return song_start_ms() - platform_song_lag_ms();
}

void GameScreen::reset_playback() {
    clock.reset(get_current_ms());
    song_started = false;
    score_saved = false;
    pause_used = false;
    paused_audio_time = 0.0f;
}

void GameScreen::reset_song_clock(double opening_delay_ms) {
    clock.reset(get_current_ms(),
                parser->metadata.offset * 1000.0 + global_data.config->general.audio_offset - opening_delay_ms);
}

void GameScreen::start_lead_in() {
    reset_song_clock();
    const double initial_ms = parser->metadata.offset * 1000 + global_data.config->general.audio_offset;
    double extra_delay = 0.0;
    for (const auto& player : players) {
        if (const std::optional<Note> first_note = player->get_first_note()) {
            const double travel_time = first_note->hit_ms - first_note->load_ms;
            extra_delay = std::max(extra_delay, initial_ms - start_delay + travel_time);
        }
    }
    if (extra_delay > 0.0) {
        clock.seek(get_current_ms(), clock.position() - extra_delay);
    }
}

void GameScreen::restart_lead_in() {
    clock.seek(get_current_ms(), clock.position());
    transition->start();
}

void GameScreen::stop_song_audio() {
    if (pending_song_load.valid()) {
        try {
            song_music = pending_song_load.get();
        } catch (const std::exception& e) {
            spdlog::warn("Failed to finish song audio load: {}", e.what());
        }
    }

    if (song_music) {
        audio.stop_sound(*song_music);
    }

    song_music.reset();
    song_started = false;
}

void GameScreen::unload_song() {
    stop_song_audio();

    if (movie.has_value()) {
        movie->stop();
    }

    movie.reset();
    players.clear();
    release_chart_resources();
    parser.reset();
    global_data.camera = CameraConfig(); // TJA camera commands must not leak out of the song
    reset_playback();
}

void GameScreen::play_song_audio(double position_seconds) {
    if (!song_music) {
        return;
    }

    audio.set_sound_pitch(*song_music, song_playback_rate());
    audio.play_sound(*song_music, VolumePreset::MUSIC);
    audio.seek_sound(*song_music, static_cast<float>(std::max(0.0, position_seconds)));
}

void GameScreen::pause_playback() {
    if (clock.is_paused()) {
        return;
    }

    clock.pause(get_current_ms());
    paused_audio_time = static_cast<float>(std::max(0.0, (clock.position() - audio_start_ms()) / 1000.0));

    if (song_music && song_started) {
        paused_audio_time = audio.get_sound_time_played(*song_music);
        audio.stop_sound(*song_music);
    }
}

void GameScreen::resume_playback(std::optional<double> chart_ms) {
    if (!clock.is_paused()) {
        return;
    }

    double current_ms = get_current_ms();

    if (chart_ms) {
        if (movie.has_value() && movie->is_started() && *chart_ms < clock.position()) {
            movie->start(audio_start_ms());
        }
        clock.seek(current_ms, *chart_ms);
        paused_audio_time = static_cast<float>(std::max(0.0, (*chart_ms - audio_start_ms()) / 1000.0));
        song_started = *chart_ms >= audio_start_ms();
    }

    clock.resume(current_ms);

    if (song_started) {
        play_song_audio(paused_audio_time);
    }
}

void GameScreen::open_pause_menu() {
    pause_playback();
    pause_menu.show_note = !result_recorded();
    pause_used |= pause_menu.show_note;
    pause_menu.open_menu(get_frame_ms(), switchable_modes());
    clear_input_buffers();
}

std::vector<PauseMenu::Mode> GameScreen::switchable_modes() const {
    struct Def {
        Screens screen;
        const char* label_key;
        const char* required_script;
        std::optional<SCO> disable_option;
    };
    static constexpr Def defs[] = {
        {Screens::GAME, "entry_game", nullptr, std::nullopt},
        {Screens::BATTLE_GAME, "entry_enso_battle", "enso_battle", SCO::DISABLE_ENSO_BATTLE},
        {Screens::AI_GAME, "entry_ai_battle", "ai_support_menu", std::nullopt},
        {Screens::GAME_PRACTICE, "entry_practice", nullptr, std::nullopt},
    };
    Screens current;
    switch (select_screen()) {
    case Screens::SONG_SELECT:
    case Screens::SONG_SELECT_2P:
        current = Screens::GAME;
        break;
    case Screens::BATTLE_SELECT:
        current = Screens::BATTLE_GAME;
        break;
    case Screens::AI_SELECT:
        current = Screens::AI_GAME;
        break;
    case Screens::PRACTICE_SELECT:
        current = Screens::GAME_PRACTICE;
        break;
    default:
        return {};
    }
    const bool solo = select_screen() != Screens::SONG_SELECT_2P && !global_data.credit.guest;
    std::vector<PauseMenu::Mode> modes;
    for (const Def& d : defs) {
        if (d.screen == current || (d.disable_option && tex.options[*d.disable_option]) ||
            (d.required_script && !script_manager.has_lua_script(d.required_script)) ||
            font_manager.get_text_label(d.label_key).empty()) {
            continue;
        }
        bool enabled = d.screen == Screens::GAME || solo;
        if (d.screen == Screens::GAME_PRACTICE) {
            enabled = enabled && global_data.credit.bncoin >= PRACTICE_BNCOIN_COST;
        }
        modes.push_back({d.screen, d.label_key, enabled});
    }
    return modes;
}

void GameScreen::close_pause_menu() {
    pause_menu.close();
    resume_playback();
    clear_input_buffers();
}

std::optional<Screens> GameScreen::update_pause_menu() {
    if (check_key_pressed(global_data.config->keys.back_key)) {
        if (!pause_menu.back()) {
            close_pause_menu();
        }
        return std::nullopt;
    }

    const bool up = is_l_kat_pressed(PlayerNum::ALL);
    const bool down = is_r_kat_pressed(PlayerNum::ALL);
    if (up || down) {
        audio.play_sound("kat", VolumePreset::HITSOUND);
        pause_menu.step(down);
    }
    if (is_l_don_pressed(PlayerNum::ALL) || is_r_don_pressed(PlayerNum::ALL)) {
        audio.play_sound("don", VolumePreset::HITSOUND);
        switch (pause_menu.confirm()) {
        case PauseMenu::Action::SWITCH_MODE:
            pause_menu.close();
            if (pause_menu.chosen_mode == Screens::GAME_PRACTICE) {
                global_data.credit.bncoin -= PRACTICE_BNCOIN_COST;
            }
            global_data.mode_switch = true;
            return on_screen_end(pause_menu.chosen_mode);
        case PauseMenu::Action::RESUME:
            close_pause_menu();
            break;
        case PauseMenu::Action::RESTART:
            pause_menu.close();
            if (!restart_from_pause()) {
                return on_screen_end(select_screen());
            }
            platform_collect_input();
            clear_input_buffers();
            break;
        case PauseMenu::Action::QUIT:
            pause_menu.close();
            return on_screen_end(select_screen());
        default:
            break;
        }
    }
    return std::nullopt;
}

bool GameScreen::restart_song() {
    try {
        unload_song();
        initialize_chart(global_data.session_data[static_cast<int>(restart_player_num())].selected_song);
    } catch (const std::exception& e) {
        spdlog::error("Could not restart the song: {}", e.what());
        return false;
    }

    if (background.has_value()) {
        for (const auto& player : players) {
            background->handle_miss_streak(player->player_num, false);
        }
    }

    result_transition = ResultTransition(scene_player_num());
    audio.play_sound("restart", VolumePreset::SOUND);
    init_skip();
    start_lead_in();
    return true;
}

std::optional<Screens> GameScreen::global_keys() {
    if (pause_menu.open) {
        return update_pause_menu();
    }

    if (check_key_pressed(global_data.config->keys.restart_key) && !restart_song()) {
        return on_screen_end(select_screen());
    }

    if (check_key_pressed(global_data.config->keys.back_key)) {
        open_pause_menu();
    }

    return std::nullopt;
}

void GameScreen::update_background(double current_ms) {
    if (movie.has_value()) {
        movie->update(clock.position());
    } else {
        bpm = players[0]->bpm;
        if (background.has_value()) {
            background->update(current_ms, bpm);
        }
    }
}

void GameScreen::save_score(const std::string& player_id, PlayerNum player_num) {
    Player* target = nullptr;

    for (const auto& player : players) {
        if (player && player->player_num == player_num) {
            target = player.get();
        }
    }

    if (!target) {
        return;
    }

    SessionData& sd = global_data.session_data[static_cast<int>(player_num)];
    auto& result = sd.result_data;

    if (pause_used || target->is_auto_play() || target->is_replay() || target->get_modifiers().subdiff != 0) {
        result.prev_score = result.score;
        return;
    }

    try {
        const auto previous = scores_manager.get_score(sd.song_hash, sd.selected_difficulty, player_id);

        if (previous) {
            result.prev_score = previous->score;
        }

        ScoreSubmissionRequest request{.player_id = player_id,
                                       .hash = sd.song_hash,
                                       .difficulty = sd.selected_difficulty,
                                       .score = completed_play_score({.score = result.score,
                                                                      .good = result.good,
                                                                      .ok = result.ok,
                                                                      .bad = result.bad,
                                                                      .drumroll = result.total_drumroll,
                                                                      .max_combo = result.max_combo},
                                                                     skipped, target->gauge->get_is_clear()),
                                       .modifiers = target->get_modifiers(),
                                       .input_log = target->input_log,
                                       .judge_params = target->judge_params()};

        const auto submission =
            score_submission_for(player_id, scores_manager, *global_data.config, sd.selected_collection,
                                 static_cast<int>(target->gauge->get_length()));

        if (const auto profile = ScoreSubmitter(scores_manager, network).submit(request, submission)) {
            result.submitted = true;
            reward_score(*target, *submission, *profile);
        }
    } catch (const std::exception& e) {
        spdlog::error("GameScreen::save_score failed for player {}: {}", player_id, e.what());
    } catch (...) {
        spdlog::error("GameScreen::save_score failed for player {}: unknown exception", player_id);
    }
}

void GameScreen::reward_score(const Player& player, const RemoteScoreSubmission& submission,
                              const PlayerData& profile) {
    const int seat = static_cast<int>(player.player_num) - 1;

    if (skipped || seat < 0 || seat > 1) {
        return;
    }

    const auto& sd = global_data.session_data[static_cast<int>(player.player_num)];
    global_data.credit.songs[seat]++;
    network.submit_don_points(seat, submission.access_code, submission.gauge, sd.song_title);
    network.submit_medals(seat, submission.access_code, is_online_battle());

    if (global_data.campaign.kinotake_team[seat] >= 0) {
        const bool duet = std::ranges::count_if(
                              players, [](const auto& p) { return p && !p->is_auto_play() && !p->is_replay(); }) == 2;

        const bool costume = profile.chara_is_costume && kinotake_costume_team(profile.chara_cos_index) >= 0;

        network.submit_kinotake(seat, submission.access_code, global_data.campaign.kinotake_team[seat],
                                sd.result_data.score, duet, costume);
    }
}

void GameScreen::resync_song(double current_ms) {
    if (!song_started || clock.is_paused()) {
        return;
    }
    if (!song_music) {
        return;
    }
    if (!audio.is_sound_playing(*song_music)) {
        return;
    }

    double audio_ms = audio.get_sound_time_played(*song_music) * 1000.0f;
    double audio_ms_adjusted = audio_ms + audio_start_ms();

    clock.synchronize(current_ms, audio_ms_adjusted, [] {
        const bool synced = global_data.config->video.vsync || platform_always_vsynced();
        return synced ? get_monitor_refresh_rate() : 0;
    });
}

void GameScreen::init_skip() {
    skip_lane = PlayerNum::ALL;
    skip_count = 0;
    skip_last = -1;
    skip_play_hits = 0;
    skipped = false;
    skip_text.reset();
    global_data.live_skip_count = -1;

    if (!tex.options[SCO::OPTION_SKIP_ROW]) {
        return;
    }

    if (global_data.player_num == PlayerNum::TWO_PLAYER || players.size() > 1) {
        return;
    }

    bool wanted = false;
    bool lane_used[3] = {false, false, false};
    const auto p1_index = static_cast<int>(PlayerNum::P1);
    const auto p2_index = static_cast<int>(PlayerNum::P2);
    for (const auto& player : players) {
        if (!player) {
            continue;
        }
        if (player->is_skip_enabled()) {
            wanted = true;
        }
        const auto pn = static_cast<int>(player->player_num);
        if (pn == p1_index || pn == p2_index) {
            lane_used[pn] = true;
        }
    }
    if (!wanted) {
        return;
    }

    if (!lane_used[p2_index]) {
        skip_lane = PlayerNum::P2;
    } else if (!lane_used[p1_index]) {
        skip_lane = PlayerNum::P1;
    }
    if (skip_lane != PlayerNum::ALL) {
        global_data.live_skip_count = 0;
    }
}

void GameScreen::update_skip() {
    if (skip_lane == PlayerNum::ALL) {
        return;
    }
    if (!skipped && !clock.is_paused()) {
        poll_skip();
    }
    push_skip_state();
}

void GameScreen::push_skip_state() {
    global_data.live_skip_count = skip_count;
    if (!background.has_value() || !background->wants_skip()) {
        return;
    }

    if (!skip_state.valid()) {
        skip_state = script_manager.lua->create_table();
    }
    sol::table& st = skip_state;
    st["count"] = skip_count;
    st["total"] = SKIP_HITS;
    st["remaining"] = SKIP_HITS - skip_count;
    st["skipped"] = skipped;
    background->handle_skip(global_data.player_num, st);
}

void GameScreen::poll_skip() {

    size_t play_hits = 0;
    for (const auto& player : players) {
        if (player) {
            play_hits += player->input_log.size();
        }
    }
    if (play_hits != skip_play_hits) {
        skip_play_hits = play_hits;
        if (skip_count > 0 && skip_count < SKIP_HITS) {
            skip_count = 0;
            skip_last = -1;
            skip_text.reset();
        }
    }

    int value = -1;
    if (is_l_kat_pressed(skip_lane)) {
        value = 1;
    } else if (is_r_kat_pressed(skip_lane)) {
        value = 0;
    }
    if (value < 0) {
        return;
    }

    if (skip_count == 0) {
        skip_count = 1;
        skip_last = value;
    } else if (value != skip_last) {
        skip_count++;
        skip_last = value;
    } else {
        return;
    }

    const bool skin_draws = background.has_value() && background->wants_skip();
    const SkinInfo* pos = skin_draws ? nullptr : tex.get_skin_config(SC::SKIP_COUNTER);
    if (pos) {
        skip_text = std::make_unique<OutlinedText>(std::to_string(skip_count) + "/" + std::to_string(SKIP_HITS),
                                                   (pos->font_size > 0 ? pos->font_size : 40), Color::WHITE,
                                                   Color::BLACK, false, 4);
    }

    if (skip_count >= SKIP_HITS) {
        do_skip();
    }
}

void GameScreen::do_skip() {
    skipped = true;
    const bool skin_draws = background.has_value() && background->wants_skip();
    const SkinInfo* used = skin_draws ? nullptr : tex.get_skin_config(SC::SKIP_USED_TEXT);
    if (used) {
        skip_text = std::make_unique<OutlinedText>(tex.skin_text("skip_used", global_data.config->general.language, ""),
                                                   (used->font_size > 0 ? used->font_size : 40), Color::WHITE,
                                                   Color::BLACK, false, 4);
    } else {
        skip_text.reset();
    }
    spdlog::info("skipped at {} ms", clock.position());
    stop_song_audio();
    song_started = true;
    if (movie.has_value()) {
        movie->stop();
    }
    for (auto& player : players) {
        if (player) {
            player->cut_to_end(clock.position());
        }
    }
}

void GameScreen::draw_skip() {
    if (background.has_value() && background->wants_skip()) {
        return;
    }
    if (!skip_text || skip_count <= 0) {
        return;
    }
    const SkinInfo* pos = tex.get_skin_config(skipped ? SC::SKIP_USED_TEXT : SC::SKIP_COUNTER);
    if (!pos) {
        return;
    }
    skip_text->draw({.x = pos->x - skip_text->width / 2.0f, .y = pos->y});
}

void GameScreen::end_song(double end_time, double transition_delay, BackgroundNotification notification) {
    if (clock.position() >= end_time + 1000 && !score_saved) {
        for (const auto& player : players) {
            const auto player_index = static_cast<int>(player->player_num);
            global_data.session_data[player_index].result_data = player->get_result_score();
        }

        for (const auto& player : players) {
            save_score(get_player_id(player->player_num), player->player_num);
        }

        for (const auto& player : players) {
            player->spawn_ending_anim(background ? &*background : nullptr);

            if (notification == BackgroundNotification::Enabled && background) {
                int g = player->get_good(), o = player->get_ok(), b = player->get_bad();
                background->handle_song_end(player->player_num, g, o, b, g + o + b);
            }
        }

        global_data.credit.songs_played += 1;
        score_saved = true;
    }

    if (clock.position() >= end_time + transition_delay && !result_transition.is_started) {
        result_transition.start();
        audio.play_sound("result_transition", VolumePreset::VOICE);
        spdlog::info("Result transition started and voice played");
    }
}

void GameScreen::update_gameplay(double current_ms) {
    poll_pending_song();
    if (transition->is_finished()) {
        start_song(clock.position());
        reset_input_lock();
    }

    resync_song(current_ms);
    update_background(current_ms);

    for (auto& player : players) {
        player->update(clock.position(), current_ms, background);
    }

    song_info.update(current_ms);
}

std::optional<Screens> GameScreen::update() {
    if (auto init = Screen::update()) {
        return init;
    }

    double current_ms = get_frame_ms();
    allnet_indicator.update(current_ms);
    clock.update(current_ms);

    transition->update(current_ms);
    if (!pause_menu.open) {
        update_gameplay(current_ms);
    }
    update_skip();
    result_transition.update(current_ms);

    if (result_transition.is_finished && !audio.is_sound_playing("result_transition")) {
        return on_screen_end(result_screen());
    }

    if (clock.position() >= players[0]->end_time) {
        const double transition_delay = global_data.config->general.fast_transitions
                                            ? kFastResultTransitionDelayMs
                                            : (players[0]->was_skipped() ? 2800.0 : 8533.34);

        end_song(players[0]->end_time, transition_delay, BackgroundNotification::Enabled);
    }
    return global_keys();
}

void GameScreen::draw_overlay(bool with_song_info) {
    if (with_song_info) {
        song_info.draw();
    }
    draw_skip();
    bool over_transition = false;
    if (!transition->is_finished()) {
        transition->draw();
        over_transition = true;
    }
    if (over_transition) {
        global_data.in_transition = true;
    }
    allnet_indicator.draw();
    if (over_transition) {
        global_data.in_transition = false;
    }
    if (result_transition.is_started) {
        result_transition.draw();
    }
    pause_menu.draw(get_frame_ms());
}

void GameScreen::draw_players() {
    if (players.size() == 1) {
        players[0]->draw(clock.position(), 0, 184 * tex.screen_scale);
    } else if (players.size() == 2) {
        players[0]->draw(clock.position(), 0, 184 * tex.screen_scale);
        players[1]->draw(clock.position(), 0, tex.get_skin_config(SC::GAME_P2_Y)->y);
        // the shared kusudama covers both lanes, so it goes over the 2P lane too
        for (const auto& player : players) {
            player->draw_shared_kusudama();
        }
    } else {
        float gap = (tex.screen_height - (players.size() * 176 * tex.screen_scale)) / (players.size() + 1);
        for (int i = 0; i < players.size(); i++) {
            float position = gap + i * ((176 * tex.screen_scale) + gap);
            players[i]->draw(clock.position(), 0, position);
        }
    }
}

void GameScreen::draw() {
    if (movie.has_value()) {
        movie->draw();
    } else if (background.has_value()) {
        background->draw_back();
    } else {
        clear_background(Color::BLACK);
    }
    draw_players();
    if (background.has_value()) {
        background->draw_fore();
    }
    draw_overlay();
}
