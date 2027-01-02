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
#include "../libs/notify.h"
#include "../objects/song_select/file_navigator/box_back.h"
#include "../objects/song_select/file_navigator/box_folder.h"
#include "../platform/platform.h"

namespace {
    constexpr double SYNC_INTERVAL_MS = 50.0;
    constexpr double CHOOSING_IDLE_KICK_MS = 60000.0;
    constexpr double AUDIO_OFFSET_ROOM_MS = 1000.0;
    constexpr double NO_PROGRESS = -std::numeric_limits<double>::infinity();

    constexpr const char* STATUS_SEARCHING = "online_searching";
    constexpr const char* STATUS_CHOOSING = "online_choosing";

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
        std::vector<std::string> views; // guest: the host's song select, applied in order
    };

    OnlineSocket match_socket;
    OnlineMatch online;
    AIMatchResult online_result;

    std::string own_access_code() {
        return get_player_id(global_data.player_num);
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
            } else if (type == "pick" && doc.HasMember("shared") && doc["shared"].IsArray()) {
                online.host = true; // from here on "host" is whoever picks the song
                online.views.clear();
                for (const auto& hash : doc["shared"].GetArray()) {
                    if (hash.IsString()) {
                        online.shared.insert(hash.GetString());
                    }
                }
            } else if (type == "view") {
                online.views.push_back(raw);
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

    using JsonWriter = rapidjson::Writer<rapidjson::StringBuffer>;

    void write_string(JsonWriter& writer, const std::string& text) {
        writer.String(text.c_str(), static_cast<rapidjson::SizeType>(text.size()));
    }

    void write_color(JsonWriter& writer, const Color& color) {
        writer.StartArray();
        for (uint8_t channel : {color.r, color.g, color.b, color.a}) {
            writer.Int(channel);
        }
        writer.EndArray();
    }

    void write_texts(JsonWriter& writer, const std::map<std::string, std::string>& texts) {
        writer.StartObject();
        for (const auto& [lang, text] : texts) {
            write_string(writer, lang);
            write_string(writer, text);
        }
        writer.EndObject();
    }

    void write_box(JsonWriter& writer, const BaseBox& box) {
        const auto* song = dynamic_cast<const SongBox*>(&box);
        const auto* folder = dynamic_cast<const FolderBox*>(&box);
        writer.StartObject();
        writer.Key("kind");
        writer.String(song ? "song" : dynamic_cast<const BackBox*>(&box) ? "back" : "folder");
        writer.Key("name");
        write_string(writer, box.text_name);
        writer.Key("genre_index");
        writer.Int(static_cast<int>(box.genre_index));
        writer.Key("genre_label");
        write_string(writer, box.genre_label);
        writer.Key("texture_index");
        writer.Int(box.texture_index);
        writer.Key("collection");
        write_string(writer, box.collection);
        writer.Key("collab");
        writer.Bool(box.collab);
        writer.Key("is_new");
        writer.Bool(box.is_new);
        writer.Key("explanation");
        writer.StartArray();
        for (const std::string& line : box.explanation) {
            write_string(writer, line);
        }
        writer.EndArray();
        writer.Key("back_color");
        writer.StartArray();
        for (const Color& color : box.back_color) {
            write_color(writer, color);
        }
        writer.EndArray();
        writer.Key("fore_color");
        write_color(writer, box.fore_color);
        writer.Key("text_color");
        write_color(writer, box.text_color);
        if (song) {
            const TJAMetadata& metadata = song->parser.metadata;
            writer.Key("title");
            write_texts(writer, metadata.title);
            writer.Key("subtitle");
            write_texts(writer, metadata.subtitle);
            writer.Key("genre");
            write_string(writer, metadata.genre);
            writer.Key("bpm");
            writer.Double(metadata.bpm);
            writer.Key("song_genre_index");
            writer.Int(static_cast<int>(song->song_genre_index));
            writer.Key("song_genre_label");
            write_string(writer, song->song_genre_label);
            writer.Key("courses");
            writer.StartArray();
            for (const auto& [difficulty, course] : metadata.course_data) {
                writer.StartArray();
                writer.Int(difficulty);
                writer.Double(course.level);
                writer.Bool(course.is_branching);
                writer.EndArray();
            }
            writer.EndArray();
            writer.Key("hashes");
            writer.StartArray();
            for (const std::string& hash : song->hashes) {
                write_string(writer, hash);
            }
            writer.EndArray();
        }
        if (folder) {
            writer.Key("tja_count");
            writer.Int(folder->tja_count);
        }
        writer.EndObject();
    }

    std::string read_string(const rapidjson::Value& doc, const char* key) {
        return doc.HasMember(key) && doc[key].IsString() ? doc[key].GetString() : "";
    }

    int read_int(const rapidjson::Value& doc, const char* key, int lo, int hi, int fallback) {
        return is_int(doc, key) ? std::clamp(doc[key].GetInt(), lo, hi) : fallback;
    }

    Color read_color(const rapidjson::Value& value) {
        if (!value.IsArray() || value.Size() != 4) {
            return Color::WHITE;
        }
        auto channel = [&](rapidjson::SizeType i) {
            return static_cast<uint8_t>(value[i].IsInt() ? std::clamp(value[i].GetInt(), 0, 255) : 255);
        };
        return {channel(0), channel(1), channel(2), channel(3)};
    }

    void read_texts(const rapidjson::Value& doc, const char* key, std::map<std::string, std::string>& texts) {
        if (!doc.HasMember(key) || !doc[key].IsObject() || doc[key].MemberCount() == 0) {
            return;
        }
        texts.clear();
        for (const auto& member : doc[key].GetObject()) {
            if (member.value.IsString()) {
                texts[member.name.GetString()] = member.value.GetString();
            }
        }
    }

    std::unique_ptr<BaseBox> read_box(const rapidjson::Value& doc, size_t index) {
        constexpr int last_genre = static_cast<int>(GenreIndex::DIFFICULTY);
        BoxDef def;
        def.name = read_string(doc, "name");
        def.genre_index =
            GenreIndex(read_int(doc, "genre_index", 0, last_genre, static_cast<int>(GenreIndex::DEFAULT)));
        def.genre_label = read_string(doc, "genre_label");
        def.texture_index = read_int(doc, "texture_index", TEXTURE_FLAT, TEXTURE_FAVORITE, TEXTURE_FLAT);
        def.collection = read_string(doc, "collection");
        def.collab = doc.HasMember("collab") && doc["collab"].IsBool() && doc["collab"].GetBool();
        if (doc.HasMember("explanation") && doc["explanation"].IsArray()) {
            const auto& lines = doc["explanation"];
            for (rapidjson::SizeType i = 0; i < std::min<rapidjson::SizeType>(lines.Size(), 3); i++) {
                def.explanation[i] = lines[i].IsString() ? lines[i].GetString() : "";
            }
        }
        const fs::path path = fs::path("online") / std::to_string(index); // nothing on disk: no images or preview
        const std::string kind = read_string(doc, "kind");
        std::unique_ptr<BaseBox> box;
        if (kind == "song") {
            SongParser parser;
            TJAMetadata& metadata = parser.metadata;
            read_texts(doc, "title", metadata.title);
            read_texts(doc, "subtitle", metadata.subtitle);
            metadata.genre = read_string(doc, "genre");
            if (doc.HasMember("bpm") && doc["bpm"].IsNumber() && std::isfinite(doc["bpm"].GetDouble())) {
                metadata.bpm = doc["bpm"].GetDouble();
            }
            if (doc.HasMember("courses") && doc["courses"].IsArray()) {
                for (const auto& course : doc["courses"].GetArray()) {
                    if (course.IsArray() && course.Size() == 3 && course[0].IsInt() && course[0].GetInt() >= 0 &&
                        course[0].GetInt() <= static_cast<int>(Difficulty::URA) && course[1].IsNumber() &&
                        course[2].IsBool()) {
                        CourseData& data = metadata.course_data[course[0].GetInt()];
                        data.level = course[1].GetDouble();
                        data.is_branching = course[2].GetBool();
                    }
                }
            }
            std::array<std::string, 5> hashes;
            if (doc.HasMember("hashes") && doc["hashes"].IsArray()) {
                const auto& list = doc["hashes"];
                for (rapidjson::SizeType i = 0; i < std::min<rapidjson::SizeType>(list.Size(), 5); i++) {
                    hashes[i] = list[i].IsString() ? list[i].GetString() : "";
                }
            }
            auto song = std::make_unique<SongBox>(path, def, std::move(parser), std::move(hashes));
            song->song_genre_index =
                GenreIndex(read_int(doc, "song_genre_index", 0, last_genre, static_cast<int>(song->genre_index)));
            song->song_genre_label = read_string(doc, "song_genre_label");
            box = std::move(song);
        } else if (kind == "back") {
            box = std::make_unique<BackBox>(path, def);
        } else {
            auto folder = std::make_unique<FolderBox>(path, def);
            folder->tja_count = read_int(doc, "tja_count", 0, std::numeric_limits<int>::max(), 0);
            box = std::move(folder);
        }
        box->is_new = doc.HasMember("is_new") && doc["is_new"].IsBool() && doc["is_new"].GetBool();
        if (doc.HasMember("back_color") && doc["back_color"].IsArray() && !doc["back_color"].Empty()) {
            box->back_color.clear();
            for (const auto& color : doc["back_color"].GetArray()) {
                box->back_color.push_back(read_color(color));
            }
            box->gradients = GradientTextures(box->back_color);
        }
        if (doc.HasMember("fore_color")) {
            box->fore_color = read_color(doc["fore_color"]);
        }
        if (doc.HasMember("text_color")) {
            box->text_color = read_color(doc["text_color"]);
        }
        return box;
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
    navigator.end_remote();
    SongSelectScreen::on_screen_start();
    search();
}

void OnlineSongSelectScreen::search() {
    online = {};
    fetching_song = false;
    download_stop.request_stop();
    restart_select_timer(get_current_ms()); // every search gets the full countdown
    search_timed_out = false;
    choosing_since_ms = -1.0;
    set_status(nullptr);
    opponent_chara.reset();
    opponent_nameplate.reset();
    reset_sent_view();
    if (!navigator.online_shared.empty() || navigator.remote) {
        navigator.online_shared.clear();
        navigator.end_remote();
        state = SongSelectState::BROWSING;
        player->reset_selection();
        navigator.init(global_data.config->paths.tja_path);
    }
    match_socket.connect(own_access_code());
    match_socket.send(hello_message());
}

void OnlineSongSelectScreen::reset_sent_view() {
    sent_boxes.clear();
    sent_cursor = -1;
    sent_diff.reset();
    sent_folder_open = false;
    view_left_out = false;
}

void OnlineSongSelectScreen::pass_pick() {
    match_socket.send(R"({"type":"pass"})");
    online.host = false;
    choosing_since_ms = -1.0;
    navigator.online_shared.clear();
    reset_sent_view();
}

void OnlineSongSelectScreen::set_status(const char* label) {
    if (label == shown_status) {
        return;
    }
    shown_status = label;
    if (label) {
        network_msg.show(label, false);
    } else {
        network_msg.hide();
    }
}

void OnlineSongSelectScreen::show_opponent() {
    const PlayerData& pd = online.opponent;
    const PlayerNum seat = global_data.player_num == PlayerNum::P1 ? PlayerNum::P2 : PlayerNum::P1;
    opponent_nameplate.emplace(pd.username, pd.title, seat, pd.dan, pd.gold, pd.rainbow, pd.title_bg);
    opponent_chara = make_chara_from_player_data(&pd, global_data.player_num == PlayerNum::P1);
    opponent_chara->set_don_colors(pd.chara_color_1, pd.chara_color_2, pd.chara_color_3);
    opponent_chara->apply_face(pd.chara_face_index);
    start_song_select_idle(*opponent_chara);
}

Screens OnlineSongSelectScreen::on_screen_end(Screens next_screen) {
    if (next_screen != Screens::ONLINE_GAME) {
        match_socket.close();
    }
    set_status(nullptr);
    opponent_chara.reset();
    opponent_nameplate.reset();
    const Screens next = SongSelectScreen::on_screen_end(next_screen);
    navigator.end_remote();
    return next;
}

void OnlineSongSelectScreen::send_view() {
    if (sent_folder_open && navigator.folder_closing()) {
        sent_folder_open = false;
        match_socket.send(R"({"type":"view","close":true})");
    }
    // an inline folder still opening its sides is settled enough to mirror; the guest plays the opening itself
    if (navigator.inline_streaming || (navigator.is_processing && !navigator.open_folder())) {
        return;
    }
    const auto& boxes = navigator.boxes();
    rapidjson::StringBuffer buffer;
    JsonWriter writer(buffer);
    writer.StartObject();
    writer.Key("type");
    writer.String("view");
    bool changed = false;
    if (!std::ranges::equal(boxes, sent_boxes,
                            [](const auto& box, const BaseBox* sent) { return box.get() == sent; })) {
        sent_boxes.clear();
        writer.Key("list");
        writer.StartArray();
        for (const auto& box : boxes) {
            sent_boxes.push_back(box.get());
            write_box(writer, *box);
        }
        writer.EndArray();
        sent_folder_open = false;
        if (const InlineState* open = navigator.open_folder(); open && open->saved_folder_box) {
            sent_folder_open = true;
            writer.Key("folder");
            write_box(writer, *open->saved_folder_box);
            writer.Key("first");
            writer.Int(open->first_song_index);
            writer.Key("count");
            writer.Int(open->songs_count);
        }
        sent_cursor = -1;
        sent_diff.reset(); // the guest rebuilds its list outside difficulty select
        changed = true;
    }
    if (navigator.cursor() != sent_cursor) {
        sent_cursor = navigator.cursor();
        writer.Key("cursor");
        writer.Int(sent_cursor);
        changed = true;
    }
    std::optional<int> diff;
    if (state == SongSelectState::SONG_SELECTED && player->selected_song) {
        diff = static_cast<int>(player->selected_difficulty);
    }
    if (diff != sent_diff) {
        sent_diff = diff;
        if (diff) {
            writer.Key("diff");
            writer.Int(*diff);
        } else {
            writer.Key("diff_closed");
            writer.Bool(true);
        }
        changed = true;
    }
    writer.EndObject();
    if (changed) {
        match_socket.send(buffer.GetString());
    }
}

void OnlineSongSelectScreen::apply_view(const rapidjson::Document& view) {
    if (view.HasMember("list") && view["list"].IsArray()) {
        const size_t most = platform_traits().most_match_boxes;
        view_left_out = most > 0 && view["list"].Size() > most;
        if (view_left_out) {
            spdlog::info("Online: the host's {} boxes are not shown", view["list"].Size());
            return;
        }
        std::vector<std::unique_ptr<BaseBox>> boxes;
        for (const auto& box : view["list"].GetArray()) {
            if (box.IsObject()) {
                boxes.push_back(read_box(box, boxes.size()));
            }
        }
        if (state != SongSelectState::BROWSING) {
            state = SongSelectState::BROWSING;
            player->reset_selection();
        }
        std::unique_ptr<FolderBox> folder;
        if (view.HasMember("folder") && view["folder"].IsObject() && is_int(view, "first") && is_int(view, "count")) {
            std::unique_ptr<BaseBox> box = read_box(view["folder"], boxes.size());
            if (auto* opened = dynamic_cast<FolderBox*>(box.get())) {
                box.release();
                folder.reset(opened);
            }
        }
        const int first = folder ? view["first"].GetInt() : 0;
        const int count = folder ? view["count"].GetInt() : 0;
        navigator.show_remote(std::move(boxes), is_int(view, "cursor") ? view["cursor"].GetInt() : 0, std::move(folder),
                              first, count);
    }
    if (!navigator.remote || view_left_out) {
        return;
    }
    if (view.HasMember("close") && navigator.open_folder()) {
        navigator.close_folder();
    }
    if (const int count = static_cast<int>(navigator.boxes().size()); count > 0 && is_int(view, "cursor")) {
        int delta = ((view["cursor"].GetInt() - navigator.cursor()) % count + count) % count;
        if (delta > count / 2) {
            delta -= count;
        }
        if (delta != 0) {
            navigator.move_by(delta);
        }
    }
    if (view.HasMember("diff_closed")) {
        if (state == SongSelectState::SONG_SELECTED) {
            navigator.exit_diff_select();
            state = SongSelectState::BROWSING;
            player->reset_selection();
        }
    } else if (is_int(view, "diff")) {
        const auto target = Difficulty(
            std::clamp(view["diff"].GetInt(), static_cast<int>(Difficulty::BACK), static_cast<int>(Difficulty::URA)));
        if (state == SongSelectState::BROWSING && dynamic_cast<SongBox*>(navigator.get_current_item())) {
            state = player->select_song();
        }
        if (state != SongSelectState::SONG_SELECTED) {
            return;
        }
        player->walk_difficulty_to(target);
        const Difficulty shown = player->selected_difficulty;
        if ((target == Difficulty::ONI && shown == Difficulty::URA) ||
            (target == Difficulty::URA && shown == Difficulty::ONI)) {
            player->toggle_ura_mode();
        }
    }
}

std::optional<Screens> OnlineSongSelectScreen::update() {
    if (auto next = SongSelectScreen::update()) {
        return next;
    }
    pump();
    network_msg.update(get_current_ms());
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
    if (state == SongSelectState::OPPONENT_PICK_SELECTED) {
        state = SongSelectState::BROWSING;
        if (online.host && !online.opponent_left) {
            pass_pick();
        }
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
    if (search_timed_out && !online.matched) {
        spdlog::info("Online: no opponent found before the countdown ran out, leaving the search");
        return on_screen_end(Screens::ENTRY);
    }
    if (online.matched && online.host && navigator.online_shared.empty()) {
        if (const size_t most = platform_traits().most_match_boxes; most > 0) {
            navigator.online_shared = scores_manager.some_paths_with(online.shared, most * 2 / 3);
            spdlog::info("Online: {} songs in the folder of shared ones, {} charts shared",
                         navigator.online_shared.size(), online.shared.size());
        } else {
            std::unordered_set<std::string> seen;
            for (const std::string& hash : online.shared) {
                if (auto path = scores_manager.get_path_by_diff_hash(hash);
                    path && seen.insert(path->string()).second) {
                    navigator.online_shared.push_back(*path);
                }
            }
        }
        std::ranges::sort(navigator.online_shared);
        navigator.end_remote();
        navigator.init(global_data.config->paths.tja_path);
    }
    if (online.matched && online.host && !online.opponent_left && !navigator.online_shared.empty()) {
        send_view();
    }
    if (online.matched && !online.host) {
        for (const std::string& raw : online.views) {
            rapidjson::Document view;
            view.Parse(raw.c_str(), raw.size());
            if (!view.HasParseError() && view.IsObject()) {
                apply_view(view);
            }
        }
        online.views.clear();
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
            const auto* shown = dynamic_cast<SongBox*>(navigator.get_current_item());
            session.selected_collection.clear();
            session.genre_index = static_cast<int>(shown ? shown->song_genre_index : GenreIndex::DEFAULT) - 1;
            session.genre_label = shown ? shown->song_genre_label : "";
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
    set_status(!online.matched ? STATUS_SEARCHING : online.host ? nullptr : STATUS_CHOOSING);
    return std::nullopt;
}

void OnlineSongSelectScreen::handle_input(double current_ms) {
    if (online.matched && online.host) {
        SongSelectScreen::handle_input(current_ms);
    }
}

// The host's song pick has its own idle kick; this only ends a search nobody answered.
void OnlineSongSelectScreen::on_select_timeout() {
    search_timed_out = true;
}

// the guest is already on its way to the game, so the host cannot just pick again
std::optional<Screens> OnlineSongSelectScreen::on_download_failed() {
    spdlog::error("Online: song download failed, leaving the match");
    notify("Song download failed");
    return on_screen_end(Screens::ENTRY);
}

void OnlineSongSelectScreen::select_song(SongBox* song) {
    if (!online.host) {
        return; // the guest's screen only mirrors the host's; the diff select timer must not pick
    }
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
        const char* seat = p1 ? "song_select_2p" : "song_select_1p";
        auto [nx, ny] = tex.nameplate_xy(seat);
        opponent_nameplate->draw(nx, ny);
        auto [cx, cy] = tex.chara_xy(seat);
        opponent_chara->draw(cx, cy, tex.chara_scale(seat));
    }
    SongSelectScreen::draw_overlays();
    network_msg.draw();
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
    audio.mute_player_sounds(
        static_cast<int>(opponent()->player_num)); // their hits arrive late; only the lane shows them
    opponent()->apply_replay_appearance(online.opponent);
}

// both charts start from the same position, so each audio offset only moves that player's audio
double OnlineGameScreen::shared_start_ms() const {
    const std::optional<Note> first_note = human()->get_first_note();
    const double travel = first_note ? first_note->hit_ms - first_note->load_ms : 0.0;
    return start_delay + std::min(-travel, parser->metadata.offset * 1000.0 - AUDIO_OFFSET_ROOM_MS);
}

// the chart waits, paused, until the server's start lands on both sides; a skin's loading card has to be gone
// first, or its own hold would pause the chart again after the start
void OnlineGameScreen::hold_until_start() {
    if (!loaded_sent && !loading_card_up()) {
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
    const bool lost = started && !match_over && match_socket.state() == OnlineSocket::State::CLOSED;
    pump();
    if (lost && !online.opponent_left) {
        spdlog::warn("Online: connection to Hiroba lost during the match");
        online.opponent_left = true;
    }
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
    if (next_screen == Screens::ONLINE_RESULT && players.size() == 2) {
        // end_song read the opponent's lane while their last hits could still be on the way
        ResultData result = opponent()->get_result_score();
        result.prev_score = result.score; // no high score mark for them
        global_data.session_data[static_cast<int>(opponent()->player_num)].result_data = result;
    }
    match_socket.close(); // a match left before its end is the opponent's forfeit win
    left_text.reset();
    audio.mute_player_sounds(0);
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
    versus.clear();
    versus_background.reset();
    if (online_result.sections.empty() || !script_manager.has_lua_script("ai_section_result")) {
        return;
    }
    audio.stop_sound("bgm");
    audio.load_screen_sounds("ai_section_result");
    board.emplace(online_result, true);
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
    versus.clear();
    versus_background.reset();
    online_result = {};
    return ResultScreen::on_screen_end(next_screen);
}

void OnlineResultScreen::make_versus() {
    versus_background.emplace(PlayerNum::TWO_PLAYER, tex.screen_width);
    for (const PlayerNum seat : {PlayerNum::P1, PlayerNum::P2}) {
        versus.emplace_back(seat, true, seat == PlayerNum::P2,
                            seat == global_data.player_num ? nullptr : &online.opponent);
    }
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
        clear_touch_pointer(); // a reveal skip tap is not a board hit
        return next;
    }
    if (fade_out && check_key_pressed(global_data.config->keys.back_key)) {
        quitting = true;
        start_fade_out();
        audio.play_sound("don", VolumePreset::HITSOUND);
        return next;
    }
    poll_touch_drum_taps();
    const PlayerNum seat = global_data.player_num;
    if (menu_confirm_pressed(seat) && board->decide()) {
        audio.play_sound("don", VolumePreset::HITSOUND);
    } else if ((is_l_kat_pressed(seat) || is_r_kat_pressed(seat)) && board->toggle()) {
        audio.play_sound("kat", VolumePreset::HITSOUND);
    }
    if (board->showing_players()) {
        if (versus.empty()) {
            make_versus();
        }
        for (auto& player : versus) {
            player.update(now, true, true);
        }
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
    if (board->showing_players() && !versus.empty()) {
        versus_background->draw();
        draw_song_info();
        for (auto& player : versus) {
            player.draw();
        }
    } else {
        board->draw_background();
        draw_song_info();
        draw_players();
    }
    board->draw();
    draw_overlay();
}
