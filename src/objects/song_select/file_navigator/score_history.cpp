#include "score_history.h"

#include <algorithm>

#include "../../../libs/network/network.h"

ScoreHistory::ScoreHistory(const std::array<std::optional<Score>, 5>& scores, const std::array<std::string, 5>& hashes,
                           double current_ms) {
    if (!script_manager.lua) {
        return;
    }

    sol::state& lua = *script_manager.lua;
    sol::table available = lua.create_table();
    int n = 1;
    for (int i = 0; i < 5; i++) {
        if (!scores[i].has_value()) {
            continue;
        }
        const Score& s = *scores[i];
        sol::table entry = lua.create_table();
        entry["diff"] = i;
        entry["score"] = s.score;
        entry["good"] = s.good;
        entry["ok"] = s.ok;
        entry["bad"] = s.bad;
        entry["drumroll"] = s.drumroll;
        available[n++] = entry;
    }

    bool is_shinuchi = global_data.config->general.score_method == ScoreMethod::SHINUCHI;

    // a board per played difficulty; an unplayed song shows its hardest non-Ura one
    for (int i = 0; i < 5; i++) {
        if (scores[i].has_value() && !hashes[i].empty()) {
            rank_queue.emplace_back(i, hashes[i]);
        }
    }
    for (int i : {3, 2, 1, 0, 4}) {
        if (rank_queue.empty() && !hashes[i].empty()) {
            rank_queue.emplace_back(i, hashes[i]);
        }
    }

    if (!load("ScoreHistory", "score_history", available, is_shinuchi, current_ms)) {
        return;
    }
    fn_update = lua_object["update"];
    fn_draw = lua_object["draw"];
    fn_set_ranking = lua_object["set_ranking"];
}

void ScoreHistory::update(double current_ms) {
    if (panel_shown && !rank_queue.empty() && fn_set_ranking.valid()) {
        const auto& [diff, hash] = rank_queue.front();
        if (auto board = network.song_leaderboard(hash)) {
            sol::state& lua = *script_manager.lua;
            sol::table entries = lua.create_table();
            for (int i = 0; i < std::min<int>(3, std::ssize(*board)); i++) {
                const RankingEntry& e = (*board)[i];
                entries[i + 1] = lua.create_table_with("name", e.username, "score", e.score, "crown", e.crown);
            }
            call(fn_set_ranking, "ScoreHistory:set_ranking", lua.create_table_with("diff", diff, "entries", entries),
                 current_ms);
            rank_queue.erase(rank_queue.begin());
        }
    }
    call(fn_update, "ScoreHistory:update", current_ms);
}
void ScoreHistory::draw(double open_ms) {
    panel_shown = open_ms >= 3000; // same delay as score_history.lua
    call(fn_draw, "ScoreHistory:draw", open_ms);
}
