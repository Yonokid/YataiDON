#include "replay_viewer.h"

#include <fstream>
#include <iterator>

#include "../libs/input/input.h"
#include "../libs/network/network.h"

bool ReplayViewerScreen::load(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    auto replay = std::make_shared<ReplayData>(parse_replay({std::istreambuf_iterator<char>(in), {}}));
    const fs::path song = file.parent_path() / "song" / replay->chart;
    if (!replay->ok || replay->chart.empty() || !fs::is_regular_file(song)) {
        spdlog::critical("Replay viewer: {} is not a playable replay", file.string());
        return false;
    }
    SessionData& session = global_data.session_data[static_cast<int>(global_data.player_num)];
    session.selected_song = song;
    session.selected_difficulty = replay->difficulty;
    session.song_hash = replay->hash;
    session.replay = std::move(replay);
    return true;
}

std::optional<Screens> ReplayViewerScreen::global_keys() {
    if (check_key_pressed(global_data.config->keys.restart_key) && !restart_song()) {
        return on_screen_end(select_screen());
    }
    return std::nullopt;
}

std::optional<Screens> ReplayViewerScreen::update() {
    static constexpr double LOOP_DELAY_MS = 2500.0;
    if (failed) {
        return std::nullopt;
    }
    if (screen_init && score_saved && clock.position() >= players[0]->end_time + LOOP_DELAY_MS && !restart_song()) {
        on_screen_end(select_screen());
        failed = true;
        return std::nullopt;
    }
    if (GameScreen::update() && !screen_init) {
        failed = true;
    }
    return std::nullopt;
}
