#include "result_2p.h"

void Result2PScreen::on_screen_start() {
    ResultScreen::on_screen_start();
    allow_retry = false;
    if (loading_graphic.has_value()) {
        unload_texture(loading_graphic.value());
        loading_graphic.reset();
    }
    background.emplace(PlayerNum::TWO_PLAYER, tex.screen_width);
    fade_in.emplace(PlayerNum::TWO_PLAYER);
    players.clear();
    players.emplace_back(PlayerNum::P1, true, false);
    players.emplace_back(PlayerNum::P2, true, true);
}

std::optional<Screens> Result2PScreen::update() {
    Screen::update();
    double current_time = get_current_ms();
    allnet_indicator.update(current_time);
    if (fade_in.has_value()) {
        fade_in->update(current_time);
    }
    update_players(current_time);

    update_input_and_timeout(current_time);

    if (fade_out) {
        fade_out->update(current_time);
        if (fade_out->is_finished) {
            if (quitting || credit_next.has_value()) {
                return on_screen_end(credit_end_screen());
            }
            global_data.returned_from_result = true;
            return on_screen_end(Screens::SONG_SELECT_2P);
        }
    }
    return std::nullopt;
}
