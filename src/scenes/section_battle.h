#pragma once

#include <array>
#include <limits>
#include <optional>
#include <unordered_map>
#include <vector>

#include "../objects/game/ai_battle_overlay.h"
#include "../objects/game/ai_match.h"
#include "game_2p.h"

class SectionBattleGame : public Game2PScreen {
protected:
    static constexpr int SELF = 0;
    static constexpr int OPPONENT = 1;

    std::optional<AIBattleOverlay> overlay;
    std::vector<double> section_starts;
    std::unordered_map<int, int> note_section;
    std::array<std::vector<AITally>, 2> tallies;
    AITally player_total;
    int section_count = 0;
    int current_section = 0;
    int sections_won = 0;
    int sections_lost = 0;
    bool match_over = false;
    std::vector<bool> section_won;

    Player* human() const;
    Player* opponent() const;
    bool overlay_active() const { return overlay && overlay->loaded(); }
    double section_end_ms(int section) const;
    int current_territory() const;

    virtual void start_match() {}
    virtual void update_opponent() {}
    virtual void on_section_closed(int) {}
    virtual void on_match_over() {}
    bool result_recorded() const override { return match_over; }
    virtual bool opponent_angry() const { return false; }
    virtual bool shows_opponent_name() const { return false; }
    // chart time the opponent's lane is final up to; a section closes only once both sides are past it
    virtual double opponent_through_ms() const { return std::numeric_limits<double>::infinity(); }
    virtual bool tied_section_won() const { return true; }
    virtual bool match_won() const { return sections_won * 2 > section_count; }

    bool has_own_stage() const override;

    void update_tallies();
    void close_finished_sections();
    bool loading_card_up() const;

private:
    struct SectionJudgments {
        std::vector<int> notes;
        std::vector<Judgments> judgments;
    };
    std::array<std::vector<SectionJudgments>, 2> judged;
    bool card_hold = false;

    void on_note(int side, int note, Judgments judgment);

    void start_sections();
    void apply_overlay_layout();
    void update_loading_hold();

public:
    Modifiers get_player_modifiers(PlayerNum pn) override;
    void initialize_chart(const fs::path& song) override;
    void on_screen_start() override;
    Screens on_screen_end(Screens next_screen) override;
    std::optional<Screens> update() override;
    void draw() override;
};
