#include "section_battle.h"

#include <algorithm>

#include "../libs/input/input.h"

static PlayerNum other_seat(PlayerNum seat) {
    return seat == PlayerNum::P1 ? PlayerNum::P2 : PlayerNum::P1;
}

Player* SectionBattleGame::human() const {
    return players[global_data.player_num == PlayerNum::P1 ? 0 : 1].get();
}

Player* SectionBattleGame::opponent() const {
    return players[global_data.player_num == PlayerNum::P1 ? 1 : 0].get();
}

Modifiers SectionBattleGame::get_player_modifiers(PlayerNum) {
    Modifiers modifiers = Game2PScreen::get_player_modifiers(global_data.player_num);
    modifiers.subdiff = global_data.session_data[static_cast<int>(global_data.player_num)].subdiff;
    modifiers.no_kusudama = true;
    return modifiers;
}

void SectionBattleGame::initialize_chart(const fs::path& song) {
    const auto seat = static_cast<int>(global_data.player_num);
    global_data.session_data[static_cast<int>(other_seat(global_data.player_num))] = global_data.session_data[seat];
    Game2PScreen::initialize_chart(song);
    start_sections();
    start_match();
    apply_overlay_layout();
}

void SectionBattleGame::start_sections() {
    const SessionData& session = global_data.session_data[static_cast<int>(global_data.player_num)];
    auto [notes, branch_m, branch_e, branch_n] = parser->notes_to_position(session.selected_difficulty);

    std::vector<double> note_ms;
    std::vector<double> barline_ms;
    auto collect = [&](const NoteList& list) {
        for (const Note& note : list.notes) {
            if (note.type == NoteType::BARLINE) {
                barline_ms.push_back(note.hit_ms);
            } else if (note.type >= NoteType::DON && note.type <= NoteType::KAT_L) {
                note_ms.push_back(note.hit_ms);
            }
        }
    };
    collect(notes);
    for (const NoteList& section : branch_m) {
        collect(section);
    }
    std::ranges::sort(note_ms);
    std::ranges::sort(barline_ms);

    section_count = ai_section_count(human()->end_time - start_delay);
    section_starts = ai_section_starts(note_ms, barline_ms, section_count);

    note_section.clear();
    auto assign = [&](const NoteList& list) {
        for (const Note& note : list.notes) {
            note_section[note.index] = ai_section_of(section_starts, note.hit_ms);
        }
    };
    assign(notes);
    for (const auto* branch : {&branch_m, &branch_e, &branch_n}) {
        for (const NoteList& section : *branch) {
            assign(section);
        }
    }

    for (auto& tally : tallies) {
        tally.assign(section_count, AITally{});
    }
    player_total = {};
    current_section = 0;
    sections_won = 0;
    sections_lost = 0;
    match_over = false;
    section_won.clear();

    for (auto& player : players) {
        player->hide_gogo_flame = true;
        player->hide_puchi();
    }
    if (overlay) {
        overlay->reset();
    }
}

void SectionBattleGame::apply_overlay_layout() {
    if (!overlay_active()) {
        return;
    }
    background.reset();
    movie.reset();
    for (auto& player : players) {
        player->place_chara_on_stage(0.0f, 0.0f);
        player->rainbow_arc = true;
        player->hide_ending_anim = true;
    }
    human()->gauge->use_script("AIGauge", "ai_battle");
    opponent()->hide_gauge = true;
    opponent()->hide_score_counter = true;
    opponent()->hide_lane_badges();
    opponent()->use_ai_lane(shows_opponent_name());
}

void SectionBattleGame::on_screen_start() {
    Game2PScreen::on_screen_start();
    tex.load_folders("game", {"ai_battle", "gauge_ai"});
    overlay.emplace();
    if (overlay->loaded()) {
        overlay->reset();
    }
    apply_overlay_layout();
    restart_lead_in();
}

Screens SectionBattleGame::on_screen_end(Screens next_screen) {
    overlay.reset();
    return Game2PScreen::on_screen_end(next_screen);
}

void SectionBattleGame::update_tallies() {
    auto recount = [this](const Player& player, std::vector<AITally>& tally) {
        tally.assign(section_count, AITally{});
        auto section_of = [this](int index) {
            const auto it = note_section.find(index);
            return it == note_section.end() ? -1 : it->second;
        };
        for (const auto& [index, judgment] : player.get_note_judgments()) {
            const int section = section_of(index);
            if (section < 0) {
                continue;
            }
            ai_count_judgment(tally[section], judgment);
        }
        for (const auto& [index, hits] : player.get_roll_hits()) {
            const int section = section_of(index);
            if (section >= 0) {
                tally[section].drumroll += hits;
            }
        }
    };
    recount(*human(), tallies[SELF]);
    recount(*opponent(), tallies[OPPONENT]);
    player_total = {};
    for (const AITally& tally : tallies[SELF]) {
        player_total.good += tally.good;
        player_total.ok += tally.ok;
        player_total.bad += tally.bad;
    }
}

double SectionBattleGame::section_end_ms(int section) const {
    return section < static_cast<int>(section_starts.size()) ? section_starts[section] : human()->end_time;
}

int SectionBattleGame::current_territory() const {
    const int section = std::min(current_section, section_count - 1);
    const int course = global_data.session_data[static_cast<int>(global_data.player_num)].selected_difficulty;
    auto judged_in_section = [&](const Player& player) {
        std::vector<std::pair<int, Judgments>> notes;
        for (const auto& [index, judgment] : player.get_note_judgments()) {
            const auto it = note_section.find(index);
            if (it != note_section.end() && it->second == section) {
                notes.emplace_back(index, judgment);
            }
        }
        std::ranges::sort(notes);
        std::vector<Judgments> judgments;
        judgments.reserve(notes.size());
        for (const auto& [index, judgment] : notes) {
            judgments.push_back(judgment);
        }
        return judgments;
    };
    return ai_territory_margin(course, judged_in_section(*human()), judged_in_section(*opponent()));
}

void SectionBattleGame::close_finished_sections() {
    while (current_section < section_count && (skipped || std::min(clock.position(), opponent_through_ms()) >=
                                                              section_end_ms(current_section) + Timing::BAD_EASY)) {
        const int margin = current_territory();
        // a skip leaves the rest to the opponent
        const bool won = !skipped && (margin > 0 || (margin == 0 && tied_section_won()));
        sections_won += won;
        sections_lost += skipped || margin < 0;
        section_won.push_back(won);
        on_section_closed(margin);
        if (overlay) {
            overlay->set_section_result(current_section, won);
        }
        ++current_section;
    }
    if (current_section == section_count && !match_over) {
        match_over = true;
        on_match_over();
        if (overlay) {
            overlay->set_match_result(match_won(), human()->get_bad() == 0);
        }
    }
}

// screen option ai_wait_loading_card: the chart waits behind the loading card, and nothing typed meanwhile reaches the
// drums
bool SectionBattleGame::loading_card_up() const {
    return tex.options[SCO::AI_WAIT_LOADING_CARD] && transition && !transition->is_finished();
}

void SectionBattleGame::update_loading_hold() {
    const bool card_up = loading_card_up();
    if (card_up != card_hold) {
        card_hold = card_up;
        card_up ? clock.pause(get_current_ms()) : clock.resume(get_current_ms());
        clear_input_buffers();
    } else if (card_up) {
        clear_input_buffers();
    }
}

std::optional<Screens> SectionBattleGame::update() {
    update_loading_hold();
    auto next = Game2PScreen::update();
    if (next || players.size() != 2) {
        return next;
    }
    update_opponent();
    // recounts every note each frame;
    update_tallies();
    close_finished_sections();
    return next;
}

void SectionBattleGame::draw() {
    if (!overlay_active()) {
        Game2PScreen::draw();
        return;
    }
    clear_background(Color::BLACK);
    const int territory = std::clamp(current_territory(), -AI_TERRITORY_MAX, AI_TERRITORY_MAX);
    const double ms = get_current_ms();
    overlay->draw_back(ms, territory);

    static constexpr float CHARA_Y = 147.0f;
    static constexpr float HUMAN_CHARA_GAP = 101.0f;
    static constexpr float OPPONENT_CHARA_GAP = 50.0f;
    static constexpr float CHARA_SCALE = 0.5f;
    const float front = overlay->border_x(territory);
    human()->move_stage_chara((front - HUMAN_CHARA_GAP) * tex.screen_scale, CHARA_Y * tex.screen_scale);
    opponent()->move_stage_chara((front + OPPONENT_CHARA_GAP) * tex.screen_scale, CHARA_Y * tex.screen_scale);
    human()->draw_stage_chara(CHARA_SCALE);
    opponent()->draw_stage_chara(CHARA_SCALE);
    overlay->draw_clash(ms, territory, opponent_angry());

    const int shown_section = std::min(current_section, section_count - 1);
    const double section_start = shown_section == 0 ? start_delay : section_end_ms(shown_section - 1);
    const double section_length = std::max(1.0, section_end_ms(shown_section) - section_start);
    const auto progress = static_cast<float>(std::clamp((clock.position() - section_start) / section_length, 0.0, 1.0));
    overlay->draw_front(ms, current_section, section_count, progress);

    draw_players();

    for (const bool is_opponent : {false, true}) {
        const AITally& tally = tallies[is_opponent ? OPPONENT : SELF][shown_section];
        overlay->draw_scoreboard(is_opponent, tally.good, tally.ok, tally.bad, tally.drumroll, shows_opponent_name());
    }
    opponent()->draw_arcs();
    overlay->draw_finale(ms);
    if (const SkinInfo* pos = tex.get_skin_config(SC::AI_GAME_SONG_INFO)) {
        song_info.draw(pos->x, pos->y);
        draw_overlay(false);
    } else {
        draw_overlay();
    }
}
