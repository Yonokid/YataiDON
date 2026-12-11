#include "online_battle.h"

#include <chrono>
#include <cmath>
#include <limits>
#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>
#include <string_view>
#include <unordered_set>

#include "../libs/file/scores.h"
#include "../libs/input/input.h"
#include "../libs/network/network.h"
#include "../libs/network/online_socket.h"

namespace {
    constexpr double SYNC_INTERVAL_MS = 50.0;
    constexpr double CHOOSING_IDLE_KICK_MS = 60000.0;
    constexpr double AUDIO_OFFSET_ROOM_MS = 1000.0;
    constexpr double NO_PROGRESS = -std::numeric_limits<double>::infinity();

    constexpr int STATUS_SEARCHING = 0;
    constexpr int STATUS_CHOOSING = 1;

    // one match, carried from select through game to result
    struct OnlineMatch {
        bool matched = false;
        bool host = false;
        bool opponent_left = false;
        PlayerData opponent;
        std::unordered_set<std::string> shared;
        std::optional<std::pair<std::string, int>> song;
        std::optional<std::chrono::steady_clock::time_point> start_at;
        InputLog inputs; // chart time without start_delay, as sent
        double through_ms = NO_PROGRESS;
    };

    OnlineSocket match_socket;
    OnlineMatch online;
    AIMatchResult online_result;

    const std::string& own_access_code() {
        return global_data.player_num == PlayerNum::P1 ? global_data.config->network.access_code_1
                                                       : global_data.config->network.access_code_2;
    }

    bool is_int(const rapidjson::Value& doc, const char* key) {
        return doc.HasMember(key) && doc[key].IsInt();
    }

    void read_inputs(const rapidjson::Document& doc) {
        if (doc.HasMember("log") && doc["log"].IsArray()) {
            for (const auto& hit : doc["log"].GetArray()) {
                if (hit.IsArray() && hit.Size() == 2 && hit[0].IsNumber() && hit[1].IsInt() && hit[1].GetInt() >= 0 &&
                    hit[1].GetInt() <= 3) {
                    online.inputs.emplace_back(hit[0].GetDouble(), static_cast<InputLogType>(hit[1].GetInt()));
                }
            }
        }
        if (doc.HasMember("through_ms") && doc["through_ms"].IsNumber()) {
            online.through_ms = std::max(online.through_ms, doc["through_ms"].GetDouble());
        }
    }

    void pump() {
        for (const std::string& raw : match_socket.receive()) {
            rapidjson::Document doc;
            doc.Parse(raw.c_str(), raw.size());
            if (doc.HasParseError() || !doc.IsObject() || !doc.HasMember("type") || !doc["type"].IsString()) {
                continue;
            }
            const std::string_view type = doc["type"].GetString();
            if (type == "matched") {
                online.matched = true;
                online.host = doc.HasMember("host") && doc["host"].IsBool() && doc["host"].GetBool();
                if (doc.HasMember("opponent") && doc["opponent"].IsObject()) {
                    online.opponent = player_data_from_json(doc["opponent"]);
                }
                if (doc.HasMember("shared") && doc["shared"].IsArray()) {
                    for (const auto& hash : doc["shared"].GetArray()) {
                        if (hash.IsString()) {
                            online.shared.insert(hash.GetString());
                        }
                    }
                }
                spdlog::info("Online: matched with {} ({})", online.opponent.username, online.host ? "host" : "guest");
            } else if (type == "song" && doc.HasMember("hash") && doc["hash"].IsString() && is_int(doc, "difficulty")) {
                online.song.emplace(doc["hash"].GetString(), doc["difficulty"].GetInt());
            } else if (type == "start" && is_int(doc, "in_ms")) {
                online.start_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(doc["in_ms"].GetInt());
            } else if (type == "inputs") {
                read_inputs(doc);
            } else if (type == "opponent_left") {
                online.opponent_left = true;
                spdlog::info("Online: opponent left");
            }
        }
    }

    std::string hello_message() {
        rapidjson::StringBuffer buffer;
        rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
        writer.StartObject();
        writer.Key("type");
        writer.String("hello");
        writer.Key("hashes");
        writer.StartArray();
        for (const std::string& hash : scores_manager.diff_hashes()) {
            writer.String(hash.c_str(), static_cast<rapidjson::SizeType>(hash.size()));
        }
        writer.EndArray();
        writer.EndObject();
        return buffer.GetString();
    }

    std::unique_ptr<OutlinedText> make_text(const char* key) {
        const SkinInfo* info = font_manager.get_text_info(key);
        const std::string label = font_manager.get_text_label(key);
        if (!info || label.empty()) {
            return nullptr;
        }
        return std::make_unique<OutlinedText>(label, info->font_size, Color::WHITE, Color::BLACK, false, 4);
    }

    void draw_centered(OutlinedText& text, float y) {
        text.draw({.x = (tex.screen_width - text.width) / 2.0f, .y = y});
    }
} // namespace

void OnlineSongSelectScreen::on_screen_start() {
    navigator.online_shared.clear();
    SongSelectScreen::on_screen_start();
    search();
}

void OnlineSongSelectScreen::search() {
    online = {};
    fetching_song = false;
    choosing_since_ms = -1.0;
    shown_status = -1;
    status_text.reset();
    opponent_chara.reset();
    opponent_nameplate.reset();
    if (!navigator.online_shared.empty()) {
        navigator.online_shared.clear();
        navigator.init(global_data.config->paths.tja_path);
    }
    match_socket.connect(own_access_code());
    match_socket.send(hello_message());
}

void OnlineSongSelectScreen::set_status(int status) {
    if (status == shown_status) {
        return;
    }
    shown_status = status;
    status_text = status == STATUS_SEARCHING  ? make_text("online_searching")
                  : status == STATUS_CHOOSING ? make_text("online_choosing")
                                              : nullptr;
}

void OnlineSongSelectScreen::show_opponent() {
    const PlayerData& pd = online.opponent;
    const PlayerNum seat = global_data.player_num == PlayerNum::P1 ? PlayerNum::P2 : PlayerNum::P1;
    opponent_nameplate.emplace(pd.username, pd.title, seat, pd.dan, pd.gold, pd.rainbow, pd.title_bg);
    opponent_chara = make_chara_from_player_data(&pd, global_data.player_num == PlayerNum::P1);
    opponent_chara->set_don_colors(pd.chara_color_1, pd.chara_color_2, pd.chara_color_3);
    opponent_chara->apply_face(pd.chara_face_index);
    opponent_chara->set_anim(AnimIndex::DON_SELECT_LOOP);
}

Screens OnlineSongSelectScreen::on_screen_end(Screens next_screen) {
    if (next_screen != Screens::ONLINE_GAME) {
        match_socket.close();
    }
    status_text.reset();
    opponent_chara.reset();
    opponent_nameplate.reset();
    return SongSelectScreen::on_screen_end(next_screen);
}

std::optional<Screens> OnlineSongSelectScreen::update() {
    if (auto next = SongSelectScreen::update()) {
        return next;
    }
    pump();
    if (online.matched && !opponent_chara) {
        show_opponent();
    }
    if (opponent_chara) {
        opponent_chara->update(get_current_ms());
        opponent_nameplate->update(get_current_ms());
    }
    if (match_socket.state() == OnlineSocket::State::CLOSED) {
        spdlog::warn("Online: connection to Hiroba lost");
        return on_screen_end(Screens::ENTRY);
    }
    if (game_transition.has_value()) {
        return std::nullopt; // the host's song is on its way; the game screen handles a vanished opponent
    }
    if (online.matched && online.host && !online.opponent_left) {
        const double now = get_current_ms();
        if (choosing_since_ms < 0.0) {
            choosing_since_ms = now;
        }
        if (now - std::max(choosing_since_ms, get_last_input_ms()) >= CHOOSING_IDLE_KICK_MS) {
            spdlog::info("Online: no input for {} s while choosing a song, leaving the match",
                         CHOOSING_IDLE_KICK_MS / 1000.0);
            return on_screen_end(Screens::ENTRY);
        }
    }
    if (online.opponent_left) {
        search();
        return std::nullopt;
    }
    if (online.matched && online.host && navigator.online_shared.empty()) {
        std::unordered_set<std::string> seen;
        for (const std::string& hash : online.shared) {
            if (auto path = scores_manager.get_path_by_diff_hash(hash); path && seen.insert(path->string()).second) {
                navigator.online_shared.push_back(*path);
            }
        }
        std::ranges::sort(navigator.online_shared);
        navigator.init(global_data.config->paths.tja_path);
    }
    if (online.matched && !online.host && online.song) {
        const auto& [hash, difficulty] = *online.song;
        auto path = scores_manager.get_path_by_diff_hash(hash);
        if (!path) {
            spdlog::error("Online: chart {} not in the local library", hash);
            return on_screen_end(Screens::ENTRY);
        }
        if (!fetching_song) {
            SessionData& session = global_data.session_data[static_cast<int>(global_data.player_num)];
            session.selected_song = *path;
            session.selected_difficulty = difficulty;
            session.song_hash = hash;
            session.subdiff = 0;
            session.ai_assigned = false;
            session.replay.reset();
            start_song_download(*path);
            fetching_song = true;
        }
        if (song_download_pending()) {
            return std::nullopt;
        }
        fetching_song = false;
        if (!song_download.get()) {
            spdlog::error("Online: could not download {}", path->string());
            return on_screen_end(Screens::ENTRY);
        }
        return on_screen_end(Screens::ONLINE_GAME);
    }
    set_status(!online.matched ? STATUS_SEARCHING : online.host ? -1 : STATUS_CHOOSING);
    return std::nullopt;
}

void OnlineSongSelectScreen::handle_input(double current_ms) {
    if (online.matched && online.host) {
        SongSelectScreen::handle_input(current_ms);
    }
}

void OnlineSongSelectScreen::on_select_timeout() {}

void OnlineSongSelectScreen::select_song(SongBox* song) {
    const int difficulty = static_cast<int>(player->selected_difficulty);
    const std::string hash = song->hash_for(difficulty);
    if (!online.shared.contains(hash)) {
        audio.play_sound("kat", VolumePreset::HITSOUND);
        navigator.exit_diff_select();
        state = SongSelectState::BROWSING;
        player->reset_selection();
        return;
    }
    SessionData& session = global_data.session_data[static_cast<int>(global_data.player_num)];
    session.subdiff = 0;
    session.ai_assigned = false;
    session.replay.reset();
    SongSelectScreen::select_song(song);

    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
    writer.StartObject();
    writer.Key("type");
    writer.String("song");
    writer.Key("hash");
    writer.String(hash.c_str(), static_cast<rapidjson::SizeType>(hash.size()));
    writer.Key("difficulty");
    writer.Int(difficulty);
    writer.EndObject();
    match_socket.send(buffer.GetString());
}

void OnlineSongSelectScreen::draw_overlays() {
    if (opponent_chara) {
        const bool p1 = global_data.player_num == PlayerNum::P1;
        auto [nx, ny] = tex.nameplate_xy(p1 ? "song_select_2p" : "song_select_1p");
        opponent_nameplate->draw(nx, ny);
        auto [cx, cy] = tex.chara_xy(p1 ? "song_select_2p" : "song_select_1p");
        opponent_chara->draw(cx, cy);
    }
    SongSelectScreen::draw_overlays();
    if (status_text) {
        draw_rectangle(0, 0, tex.screen_width, tex.screen_height, Color(0, 0, 0, 160));
        draw_centered(*status_text, (tex.screen_height - status_text->height) / 2.0f);
    }
}

Modifiers OnlineGameScreen::get_player_modifiers(PlayerNum pn) {
    Modifiers modifiers = SectionBattleGame::get_player_modifiers(pn);
    modifiers.auto_play = false;
    return modifiers;
}

void OnlineGameScreen::start_match() {
    inputs_sent = 0;
    last_sync_ms = 0.0;
    loaded_sent = false;
    started = false;
    opponent_final = false;
    left_text.reset();
    online_result = {};
    online.inputs.clear();
    online.through_ms = NO_PROGRESS;
    opponent()->start_live_replay();
    opponent()->apply_replay_appearance(online.opponent);
}

// both charts start from the same position, so each audio offset only moves that player's audio
double OnlineGameScreen::shared_start_ms() const {
    const std::optional<Note> first_note = human()->get_first_note();
    const double travel = first_note ? first_note->hit_ms - first_note->load_ms : 0.0;
    return start_delay + std::min(-travel, parser->metadata.offset * 1000.0 - AUDIO_OFFSET_ROOM_MS);
}

// the chart waits, paused, until the server's start lands on both sides
void OnlineGameScreen::hold_until_start() {
    if (!loaded_sent) {
        match_socket.send(R"({"type":"loaded"})");
        loaded_sent = true;
    }
    if (online.start_at && std::chrono::steady_clock::now() >= *online.start_at) {
        started = true;
        clock.resume(get_current_ms());
        clock.seek(get_current_ms(), shared_start_ms());
        return;
    }
    clock.pause(get_current_ms());
    clear_input_buffers();
}

std::optional<Screens> OnlineGameScreen::update() {
    pump();
    if (!started && players.size() == 2) {
        if (online.opponent_left || match_socket.state() == OnlineSocket::State::CLOSED) {
            return on_screen_end(Screens::ONLINE_SELECT);
        }
        hold_until_start();
    }
    return SectionBattleGame::update();
}

void OnlineGameScreen::update_opponent() {
    if (!online.inputs.empty() || online.through_ms != NO_PROGRESS) {
        InputLog shifted;
        shifted.reserve(online.inputs.size());
        for (const auto& [ms, type] : online.inputs) {
            shifted.emplace_back(ms + start_delay, type);
        }
        opponent()->append_replay(shifted, online.through_ms + start_delay);
        online.inputs.clear();
    }
    if (online.opponent_left) {
        opponent()->end_live_replay();
        if (!left_text) {
            left_text = make_text("online_opponent_left");
        }
    }
    if (started) {
        send_inputs(false);
    }
}

// own hits since the last send, in chart time without start_delay (each side has its own)
void OnlineGameScreen::send_inputs(bool force) {
    const double now = get_current_ms();
    const InputLog& log = human()->input_log;
    if (!force && log.size() == inputs_sent && now - last_sync_ms < SYNC_INTERVAL_MS) {
        return;
    }
    last_sync_ms = now;
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
    writer.StartObject();
    writer.Key("type");
    writer.String("inputs");
    writer.Key("log");
    writer.StartArray();
    for (size_t i = inputs_sent; i < log.size(); ++i) {
        writer.StartArray();
        writer.Double(log[i].first - start_delay);
        writer.Int(static_cast<int>(log[i].second));
        writer.EndArray();
    }
    writer.EndArray();
    writer.Key("through_ms");
    writer.Double(clock.position() - start_delay);
    writer.EndObject();
    inputs_sent = log.size();
    match_socket.send(buffer.GetString());
}

bool OnlineGameScreen::match_won() const {
    return sections_won != sections_lost ? sections_won > sections_lost
                                         : human()->get_score() > opponent()->get_score();
}

void OnlineGameScreen::on_match_over() {
    send_inputs(true);
    spdlog::info("Online battle over: sections {}-{} of {}, score {}-{}", sections_won, sections_lost, section_count,
                 human()->get_score(), opponent()->get_score());

    for (int section = 0; section < section_count; ++section) {
        const AITally& tally = tallies[SELF][section];
        online_result.sections.push_back({tally.good, tally.ok, tally.bad, tally.drumroll, section_won[section]});
    }
    online_result.won = match_won();
    const SessionData& session = global_data.session_data[static_cast<int>(global_data.player_num)];
    const auto& courses = parser->metadata.course_data;
    const auto course = courses.find(session.selected_difficulty);
    online_result.stars = std::clamp(course == courses.end() ? 1 : static_cast<int>(course->second.level), 1, 10);

    const std::string log = input_log_to_json(human()->input_log);
    const std::string params = judge_params_to_json(human()->judge_params());
    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
    writer.StartObject();
    writer.Key("type");
    writer.String("finish");
    writer.Key("sections_won");
    writer.Int(sections_won);
    writer.Key("sections_total");
    writer.Int(section_count);
    writer.Key("score");
    writer.Int(human()->get_score());
    writer.Key("input_log");
    writer.String(log.c_str(), static_cast<rapidjson::SizeType>(log.size()));
    writer.Key("judge_params");
    writer.String(params.c_str(), static_cast<rapidjson::SizeType>(params.size()));
    writer.EndObject();
    match_socket.send(buffer.GetString());
}

double OnlineGameScreen::opponent_through_ms() const {
    return opponent_final || online.opponent_left ? std::numeric_limits<double>::infinity()
                                                  : online.through_ms + start_delay;
}

std::optional<Screens> OnlineGameScreen::global_keys() {
    if (check_key_pressed(global_data.config->keys.back_key)) {
        return on_screen_end(Screens::ONLINE_SELECT);
    }
    return std::nullopt;
}

Screens OnlineGameScreen::on_screen_end(Screens next_screen) {
    if (next_screen == Screens::ONLINE_RESULT && !match_over && players.size() == 2) {
        // the opponent's stream lagged past the song's end: settle on what arrived so the finish still goes out
        opponent_final = true;
        update_tallies();
        close_finished_sections();
    }
    match_socket.close(); // a match left before its end is the opponent's forfeit win
    left_text.reset();
    return SectionBattleGame::on_screen_end(next_screen);
}

void OnlineGameScreen::draw() {
    SectionBattleGame::draw();
    if (left_text) {
        draw_centered(*left_text, tex.screen_height * 0.1f);
    }
}

void OnlineResultScreen::on_screen_start() {
    ResultScreen::on_screen_start();
    allow_retry = false;
    board.reset();
    board_started = false;
    if (online_result.sections.empty() || !script_manager.has_lua_script("ai_section_result")) {
        return;
    }
    audio.stop_sound("bgm");
    audio.load_screen_sounds("ai_section_result");
    board.emplace(online_result);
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

Screens OnlineResultScreen::on_screen_end(Screens next_screen) {
    board.reset();
    online_result = {};
    return ResultScreen::on_screen_end(next_screen);
}

std::optional<Screens> OnlineResultScreen::update() {
    auto next = ResultScreen::update();
    if (next || !board || exiting()) {
        return next;
    }
    const double now = get_current_ms();
    board->update(now);
    if (!board_started) {
        if (ResultScreen::reveal_end_ms() <= 0) {
            return next;
        }
        board_started = true;
        skipped_time = skipped_time > 0 ? skipped_time : now;
        board->begin(AIBattleProgress{});
        clear_input_buffers();
        return next;
    }
    if (fade_out && check_key_pressed(global_data.config->keys.back_key)) {
        quitting = true;
        start_fade_out();
        audio.play_sound("don", VolumePreset::HITSOUND);
        return next;
    }
    const PlayerNum seat = global_data.player_num;
    if (menu_confirm_pressed(seat) && board->decide()) {
        audio.play_sound("don", VolumePreset::HITSOUND);
    } else if ((is_l_kat_pressed(seat) || is_r_kat_pressed(seat)) && board->toggle()) {
        audio.play_sound("kat", VolumePreset::HITSOUND);
    }
    if (board->is_done()) {
        begin_exit();
        clear_input_buffers();
    }
    return next;
}

void OnlineResultScreen::draw() {
    if (!board) {
        ResultScreen::draw();
        return;
    }
    board->draw_background();
    draw_song_info();
    draw_players();
    board->draw();
    draw_overlay();
}
