#pragma once

#include <memory>
#include <optional>
#include <rapidjson/document.h>

#include "../libs/gfx/text.h"
#include "../objects/global/network_msg.h"
#include "../objects/result/ai_section_result.h"
#include "result.h"
#include "section_battle.h"
#include "song_select.h"

class OnlineSongSelectScreen : public SongSelectScreen {
    NetworkMsg network_msg;
    const char* shown_status = nullptr;
    bool fetching_song = false;
    bool search_timed_out = false; // the countdown ran out before an opponent was found
    double choosing_since_ms = -1.0;
    std::unique_ptr<Chara3D> opponent_chara;
    std::optional<Nameplate> opponent_nameplate;
    std::vector<const BaseBox*> sent_boxes;
    int sent_cursor = -1;
    std::optional<int> sent_diff;
    bool sent_folder_open = false;
    bool view_left_out = false;

    void search();
    void pass_pick();
    void reset_sent_view();
    void send_view();
    void apply_view(const rapidjson::Document& view);
    void show_opponent();
    void set_status(const char* label);

protected:
    Screens get_game_screen_target() override { return Screens::ONLINE_GAME; }
    bool hides_dan() override { return true; }
    bool allows_second_player_join() override { return false; }
    void handle_input(double current_ms) override;
    void on_select_timeout() override;
    void select_song(SongBox* song) override;
    std::optional<Screens> on_download_failed() override;
    void draw_overlays() override;

public:
    void on_screen_start() override;
    Screens on_screen_end(Screens next_screen) override;
    std::optional<Screens> update() override;
};

class OnlineGameScreen : public SectionBattleGame {
    size_t inputs_sent = 0;
    double last_sync_ms = 0.0;
    bool loaded_sent = false;
    bool started = false;
    bool opponent_final = false;
    std::unique_ptr<OutlinedText> left_text;

    void hold_until_start();
    double shared_start_ms() const;
    void send_inputs(bool force);

protected:
    Screens select_screen() const override { return Screens::ONLINE_SELECT; }
    Screens result_screen() const override { return Screens::ONLINE_RESULT; }
    bool is_online_battle() const override { return true; }
    Modifiers get_player_modifiers(PlayerNum pn) override;
    bool shows_opponent_name() const override { return true; }
    void start_match() override;
    void update_opponent() override;
    void on_match_over() override;
    // no pause or restart: the opponent's chart keeps going; back leaves the match
    std::optional<Screens> global_keys() override;
    double opponent_through_ms() const override;
    bool tied_section_won() const override { return false; }
    bool two_player_audio() const override { return false; }
    bool match_won() const override;

public:
    Screens on_screen_end(Screens next_screen) override;
    std::optional<Screens> update() override;
    void draw() override;
};

class OnlineResultScreen : public ResultScreen {
    std::optional<AISectionBoard> board;
    bool board_started = false;
    // the board's third page: both score panels, laid out as a 2P result
    std::deque<ResultPlayer> versus;
    std::optional<ResultBackground> versus_background;

    void make_versus();

protected:
    bool owns_back_key() const override { return board.has_value(); }
    Screens select_screen() const override { return Screens::ONLINE_SELECT; }
    double reveal_end_ms() override { return board ? 0.0 : ResultScreen::reveal_end_ms(); }
    void handle_input(double current_ms) override {
        if (!board_started) {
            ResultScreen::handle_input(current_ms);
        }
    }

public:
    void on_screen_start() override;
    Screens on_screen_end(Screens next_screen) override;
    std::optional<Screens> update() override;
    void draw() override;
};
