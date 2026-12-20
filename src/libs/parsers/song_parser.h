#pragma once

#include <variant>
#ifdef SUPPORT_FUMEN
#include "../optional/fumen.h"
#endif
#include "../global_data.h"
#include "osu.h"
#include "tja.h"

// Exposes the same public interface as TJAParser so existing code
// can be updated by substituting SongParser for TJAParser.
class SongParser {
public:
    TJAMetadata metadata;
    TJAEXData ex_data;
    fs::path file_path;
    int start_delay = 0;
    PlayerNum player_num = PlayerNum::ALL;

    SongParser() = default;
    SongParser(const fs::path& path, int start_delay = 0, PlayerNum player_num = PlayerNum::ALL);
    static SongParser from_tja_text(std::string_view text, int start_delay = 0);
    void get_metadata() {}
    std::string get_difficulty_name();

    std::tuple<NoteList, std::deque<NoteList>, std::deque<NoteList>, std::deque<NoteList>> notes_to_position(int diff);

    std::string get_song_hash();
    std::string get_diff_hash(int difficulty);

#ifdef SUPPORT_FUMEN
    std::variant<TJAParser, OsuParser, FumenParser> impl;
#else
    std::variant<TJAParser, OsuParser> impl;
#endif

private:
    void sync();
};
