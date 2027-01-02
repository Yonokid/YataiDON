#pragma once

#include <memory>
#include <optional>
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
    SongParser(const SongParser& other);
    SongParser& operator=(const SongParser& other);
    SongParser(SongParser&&) = default;
    SongParser& operator=(SongParser&&) = default;
    ~SongParser() = default;
    static SongParser from_tja_text(std::string_view text, int start_delay = 0);
    void get_metadata() {}
    std::string get_difficulty_name();

    std::tuple<NoteList, std::deque<NoteList>, std::deque<NoteList>, std::deque<NoteList>> notes_to_position(int diff);

    std::string get_diff_hash(int difficulty);
    void release_chart();

    std::string browse_data() const;
    static std::optional<SongParser> from_browse_data(const fs::path& path,
                                                      const std::vector<std::pair<std::string, std::string>>& titles,
                                                      const std::vector<std::pair<std::string, std::string>>& subtitles,
                                                      const std::string& browse);

    TJAParser* tja() { return std::get_if<TJAParser>(&chart()); }
#ifdef SUPPORT_FUMEN
    bool is_fumen() const { return impl && std::holds_alternative<FumenParser>(*impl); }
#endif

private:
#ifdef SUPPORT_FUMEN
    using Chart = std::variant<TJAParser, OsuParser, FumenParser>;
#else
    using Chart = std::variant<TJAParser, OsuParser>;
#endif
    // Made only when the chart is needed: even an empty one takes 14 allocations, and song select holds one per song.
    std::unique_ptr<Chart> impl;
    bool from_cache = false;
    std::string cached_difficulty_name;

    Chart& chart();
    void sync();
};
