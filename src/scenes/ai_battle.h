#pragma once

#include <memory>
#include <optional>
#include <random>

#include "../objects/result/ai_reward_flow.h"
#include "../objects/result/ai_section_result.h"
#include "../objects/song_select/story_script.h"
#include "../objects/song_select/subdiff_picker.h"
#include "result.h"
#include "section_battle.h"
#include "song_select.h"

static constexpr int AI_ASSIGNED_RANK = 10;

class AISongSelectScreen : public SongSelectScreen {
    SubdiffPicker picker;
    std::unique_ptr<StoryScript> intro;
    std::unique_ptr<Chara3D> ai_chara;

    AIBattleStatus status;
    bool wants_intro = false;

    double ai_cheer_ms = 0.0;

    void play_call_voice();
    void start_ai_idle();

protected:
    std::span<const std::string> other_mode_folders() const override;
    Screens get_game_screen_target() override { return Screens::AI_GAME; }
    bool hides_dan() override { return true; }
    fs::path bgm_override() override {
        const fs::path bgm = "Sounds/ai_select/bgm.ogg";
        return fs::exists(resolve_skin_path(bgm)) ? bgm : fs::path{}; // skins without it keep the normal select music
    }
    bool shows_ai_assigned() override { return status.answered && status.rank == AI_ASSIGNED_RANK; }
    bool allows_second_player_join() override { return false; }
    void select_song(SongBox* song) override;
    std::optional<Screens> on_download_failed() override;
    void handle_input_selecting() override;
    void draw_overlays() override;
    bool popup_open() override { return SongSelectScreen::popup_open() || picker.hovered_course(state, *player) >= 0; }

public:
    void on_screen_start() override;
    Screens on_screen_end(Screens next_screen) override;
    std::optional<Screens> update() override;
    void draw() override;
};

class AIGameScreen : public SectionBattleGame {
    std::mt19937 rng{std::random_device{}()};
    AIBrain brain;
    size_t ai_hits_seen = 0;
    std::vector<DrumType> roll_echo; // the player's roll hits the AI has yet to repeat

    void record_match(const SessionData& session);

protected:
    Screens select_screen() const override { return Screens::AI_SELECT; }
    Screens result_screen() const override { return Screens::AI_RESULT; }
    void start_match() override;
    void on_section_closed(int margin) override { brain.on_section_end(margin); }
    void on_match_over() override;
    bool opponent_angry() const override { return brain.anger > 0; }
    void update_opponent() override;

public:
    Modifiers get_player_modifiers(PlayerNum pn) override;
    void on_screen_start() override;
};

class AIResultScreen : public ResultScreen {
    std::optional<AISectionBoard> board;
    std::optional<AIRewardFlow> flow;
    bool board_started = false;

protected:
    bool owns_back_key() const override { return board.has_value(); }
    Screens select_screen() const override { return Screens::AI_SELECT; }
    double reveal_end_ms() override;
    // confirm presses are consumed on read, so the base must not see them once the board has the drum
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
