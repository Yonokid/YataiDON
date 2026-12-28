#include "song_select_2p.h"

#include "../libs/input/input.h"
#include "../libs/network/network.h"

void SongSelect2PScreen::on_screen_start() {
    SongSelectScreen::on_screen_start();
    player_2 = std::make_unique<SongSelectPlayer>(PlayerNum::P2);
    player_2->script = script.get();
    player->partner = player_2.get();
    player_2->partner = player.get();

    for (auto* p : {player.get(), player_2.get()}) {
        p->solo = false;
        p->shared_start_voice = p->own_start_voice();
    }
}

static void init_player_diffs(SongSelectPlayer* p, SongBox* song) {
    p->selected_song = true;
    p->curr_diffs = song->get_diffs();
    p->init_diff_cursor();
    p->selected_diff_bounce->start();
    p->selected_diff_fadein->start();
}

void SongSelect2PScreen::handle_input_browsing(double current_ms) {
    SongSelectState s1 = player->handle_input_browsing(current_ms);
    SongSelectState s2 = SongSelectState::BROWSING;
    if (s1 == SongSelectState::BROWSING && !navigator.is_processing && !navigator.diff_sort_ready()) {
        s2 = player_2->handle_input_browsing(current_ms);
    }

    if (s1 == SongSelectState::SONG_SELECTED) {
        if (auto* song = dynamic_cast<SongBox*>(navigator.get_current_item())) {
            init_player_diffs(player_2.get(), song);
            state = s1;
        }
        return;
    }
    if (s2 == SongSelectState::SONG_SELECTED) {
        if (auto* song = dynamic_cast<SongBox*>(navigator.get_current_item())) {
            init_player_diffs(player.get(), song);
            state = s2;
        }
        return;
    }
    if (s1 != SongSelectState::BROWSING) {
        state = s1;
    } else if (s2 != SongSelectState::BROWSING) {
        state = s2;
    }
}

SongSelectState SongSelect2PScreen::select_on_timeout() {
    const SongSelectState next = player->select_song();
    if (next == SongSelectState::SONG_SELECTED) {
        if (auto* song = dynamic_cast<SongBox*>(navigator.get_current_item())) {
            init_player_diffs(player_2.get(), song);
        }
    }
    return next;
}

void SongSelect2PScreen::handle_input_selecting() {
    bool ura_1p = player->is_ura;
    bool ura_2p = player_2->is_ura;

    for (auto* p : {player.get(), player_2.get()}) {
        if (!p->is_ready) {
            p->handle_input_selecting();
        }
    }

    if (player->is_ura != ura_1p && !player_2->is_ready) {
        player_2->sync_ura(player->is_ura);
    }

    if (player_2->is_ura != ura_2p && !player->is_ready) {
        player->sync_ura(player_2->is_ura);
    }
}

std::optional<Screens> SongSelect2PScreen::update() {
    if (auto next = Screen::update()) {
        return next;
    }
    SongSelectState prev_state = state;
    double current_time = get_current_ms();
    allnet_indicator.update(current_time);
    update_selection_ui(current_time, true);
    update_diff_sort(current_time);
    resolve_select_timeout(current_time);
    resolve_diff_select_timeout(current_time);

    poll_song_jump(current_time);
    handle_input(current_time);

    player->update(current_time);
    player_2->update(current_time);

    if (player->is_ready && player_2->is_ready && !game_transition.has_value() &&
        player->selected_difficulty >= Difficulty::EASY && player_2->selected_difficulty >= Difficulty::EASY) {
        if (auto* item = dynamic_cast<SongBox*>(navigator.get_current_item())) {
            select_song(item);
        }
    }

    if (!game_transition.has_value() && ((player->is_ready && player->selected_difficulty == Difficulty::BACK) ||
                                         (player_2->is_ready && player_2->selected_difficulty == Difficulty::BACK))) {
        navigator.exit_diff_select();
        state = SongSelectState::BROWSING;
        player->reset_selection();
        player_2->reset_selection();
    }

    if (screen_init) {
        navigator.update(current_time);
        update_box_bgm();
    }

    if (game_transition.has_value()) {
        game_transition->update(current_time);
        if (game_transition->is_finished() && !player->is_voice_playing() && !player_2->is_voice_playing() &&
            !song_download_pending()) {
            return song_download.get() ? on_screen_end(get_game_screen_target()) : on_download_failed();
        }
    }

    if (check_key_pressed(global_data.config->keys.back_key) && !game_transition.has_value() &&
        global_data.config->limits.song_limit <= 0 && !select_time_up) {
        return on_screen_end(Screens::ENTRY);
    }

    if (state == SongSelectState::TUTORIAL_SELECTED) {
        return on_screen_end(Screens::TUTORIAL);
    }
    if (state == SongSelectState::NORMAL_MODE_SELECTED) {
        return on_screen_end(Screens::SONG_SELECT_2P);
    }
    if (state == SongSelectState::WAIWAI_TUTORIAL_SELECTED) {
        return on_screen_end(Screens::WAIWAI_TUTORIAL);
    }
    if (state == SongSelectState::WAIWAI_MODE_SELECTED) {
        return on_screen_end(Screens::WAIWAI_SONG_SELECT);
    }

    if (state != prev_state) {
        on_selection_state_changed(prev_state, current_time);
    }

    return std::nullopt;
}

void SongSelect2PScreen::draw() {
    navigator.draw_background();
    player->draw_background_diffs(state);
    player_2->draw_background_diffs(state);
    bool same_diff = (player->selected_difficulty == player_2->selected_difficulty);
    if (state == SongSelectState::SONG_SELECTED) {
        if (script && script->has_box_bg()) {
            navigator.draw_diff_select_bg();
        }

        for (auto* p : {player.get(), player_2.get()}) {
            if (p->selected_song) {
                p->try_lua_selector(same_diff, navigator.get_diff_fade_in(), 0);
            }
        }
    }
    if (screen_init) {
        navigator.draw();
    }
    script->draw_footer();

    player->draw(state, same_diff, navigator.get_diff_fade_in());
    player_2->draw(state, same_diff, navigator.get_diff_fade_in());

    draw_overlays();

    const bool popup_open = (player->neiro_selector.has_value() || player->modifier_selector.has_value() ||
                             player_2->neiro_selector.has_value() || player_2->modifier_selector.has_value());
    if (screen_init && !popup_open) {
        navigator.draw_score_history();
    }

    if (diff_sort_selector) {
        diff_sort_selector->draw();
    }
    if (search_box) {
        search_box->draw(script.get());
    }
    if (game_transition.has_value()) {
        game_transition->draw();
        global_data.in_transition = true;
        coin_overlay.draw();
        global_data.in_transition = false;
    }
    script->draw_top(-1.0f);
}
