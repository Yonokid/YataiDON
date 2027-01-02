#include "song_parser.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <format>
#include <system_error>
#include <utility>

namespace {
    std::string lower_extension(const fs::path& path) {
        std::string ext = path.extension().string();
        std::ranges::transform(ext, ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return ext;
    }

    bool is_osu(const fs::path& path) {
        return lower_extension(path) == ".osu";
    }
} // namespace

SongParser::SongParser(const fs::path& path, int start_delay, PlayerNum player_num)
    : start_delay(start_delay), player_num(player_num) {
    // A gen 4 song is a folder of chart files rather than a single file.
    std::string ext = lower_extension(path);
#ifdef SUPPORT_FUMEN
    std::error_code dir_ec;
    const bool is_dir = fs::is_directory(path, dir_ec);
    if (dir_ec) {
        throw fs::filesystem_error("SongParser: cannot stat chart path", path, dir_ec);
    }
    if (is_dir) {
        impl = std::make_unique<Chart>(std::in_place_type<FumenParser>, path, start_delay);
    } else if (ext == ".osu") {
        impl = std::make_unique<Chart>(std::in_place_type<OsuParser>, path);
    } else if (ext == ".bin") {
        impl = std::make_unique<Chart>(std::in_place_type<FumenParser>, path, start_delay);
    } else if (ext == ".tja") {
        impl = std::make_unique<Chart>(std::in_place_type<TJAParser>, path, start_delay, static_cast<int>(player_num));
    } else {
        spdlog::warn("SongParser: unrecognized chart extension '{}' for {} -- treating as TJA", ext, path.string());
        impl = std::make_unique<Chart>(std::in_place_type<TJAParser>, path, start_delay, static_cast<int>(player_num));
    }
#else
    if (ext == ".osu") {
        impl = std::make_unique<Chart>(std::in_place_type<OsuParser>, path);
    } else {
        if (ext != ".tja") {
            spdlog::warn("SongParser: unrecognized chart extension '{}' for {} -- treating as TJA", ext, path.string());
        }
        impl = std::make_unique<Chart>(std::in_place_type<TJAParser>, path, start_delay, static_cast<int>(player_num));
    }
#endif
    sync();
}

SongParser::SongParser(const SongParser& other)
    : metadata(other.metadata), ex_data(other.ex_data), file_path(other.file_path), start_delay(other.start_delay),
      player_num(other.player_num), impl(other.impl ? std::make_unique<Chart>(*other.impl) : nullptr),
      from_cache(other.from_cache), cached_difficulty_name(other.cached_difficulty_name) {}

SongParser& SongParser::operator=(const SongParser& other) {
    if (this != &other) {
        *this = SongParser(other);
    }
    return *this;
}

SongParser::Chart& SongParser::chart() {
    if (!impl) {
        if (!from_cache) {
            impl = std::make_unique<Chart>();
        } else if (is_osu(file_path)) {
            impl = std::make_unique<Chart>(std::in_place_type<OsuParser>, file_path);
        } else {
            impl = std::make_unique<Chart>(std::in_place_type<TJAParser>, file_path, metadata, ex_data);
        }
    }
    return *impl;
}

SongParser SongParser::from_tja_text(std::string_view text, int start_delay) {
    SongParser parser;
    parser.start_delay = start_delay;
    parser.impl = std::make_unique<Chart>(TJAParser::from_text(text, start_delay));
    parser.sync();
    return parser;
}

void SongParser::sync() {
    std::visit(
        [this](auto& p) {
            metadata = p.metadata;
            ex_data = p.ex_data;
            file_path = p.file_path;
        },
        chart());
}

std::string SongParser::get_difficulty_name() {
    if (from_cache && !impl && is_osu(file_path)) {
        return cached_difficulty_name;
    }
    return std::visit([](auto& p) { return p.get_difficulty_name(); }, chart());
}

std::tuple<NoteList, std::deque<NoteList>, std::deque<NoteList>, std::deque<NoteList>>
SongParser::notes_to_position(int diff) {
    return std::visit([diff](auto& p) { return p.notes_to_position(diff); }, chart());
}

void SongParser::release_chart() {
    if (auto* tja = std::get_if<TJAParser>(impl.get())) {
        tja->release_chart();
    } else if (from_cache) {
        impl.reset();
    }
}

std::string SongParser::get_diff_hash(int difficulty) {
    return std::visit([difficulty](auto& p) { return p.get_diff_hash(difficulty); }, chart());
}

// Browse data: key \x1f value pairs separated by \x1e (as the song cache's other text columns), numbers written
// shortest-exact. Keys: genre, wave, preimage, bgmovie, movieoffset, scene, demostart, bpm, offset, sfd, atitle,
// exn, exo, exl, diff (an .osu chart's name for its difficulty) and c<course> = "<level>|<branching>|<papamama>".
std::string SongParser::browse_data() const {
    const auto* tja = std::get_if<TJAParser>(impl.get());
    const auto* osu = std::get_if<OsuParser>(impl.get());
    if (impl && tja == nullptr && osu == nullptr) {
        return "";
    }
    const TJAMetadata& m = tja ? tja->metadata : metadata;
    const TJAEXData& ex = tja ? tja->ex_data : ex_data;
    std::string out;
    const auto add = [&](std::string_view key, std::string_view value) {
        if (!out.empty()) {
            out += '\x1e';
        }
        out += key;
        out += '\x1f';
        out += value;
    };
    const auto u8 = [](const fs::path& p) {
        const auto s = p.u8string();
        return std::string(s.begin(), s.end());
    };
    add("genre", m.genre);
    add("wave", u8(m.wave));
    add("preimage", u8(m.preimage));
    add("bgmovie", u8(m.bgmovie));
    add("movieoffset", std::format("{}", m.movieoffset));
    add("scene", m.scene_preset);
    add("demostart", std::format("{}", m.demostart));
    add("bpm", std::format("{}", m.bpm));
    add("offset", std::format("{}", m.offset));
    add("sfd", m.subtitle_full_display ? "1" : "0");
    add("atitle", m.audio_tagged_title);
    add("exn", ex.new_audio ? "1" : "0");
    add("exo", ex.old_audio ? "1" : "0");
    add("exl", ex.limited_time ? "1" : "0");
    if (osu != nullptr) {
        add("diff", osu->difficulty_name);
    }
    for (const auto& [course, data] : m.course_data) {
        add(std::format("c{}", course),
            std::format("{}|{}|{}", data.level, data.is_branching ? 1 : 0, data.papamama ? 1 : 0));
    }
    return out;
}

std::optional<SongParser>
SongParser::from_browse_data(const fs::path& path, const std::vector<std::pair<std::string, std::string>>& titles,
                             const std::vector<std::pair<std::string, std::string>>& subtitles,
                             const std::string& browse) {
    if (browse.empty() || (lower_extension(path) != ".tja" && !is_osu(path))) {
        return std::nullopt;
    }
    TJAMetadata m;
    TJAEXData ex;
    std::string difficulty_name;
    m.title.clear();
    m.subtitle.clear();
    for (const auto& [lang, text] : titles) {
        m.title[lang] = text;
    }
    for (const auto& [lang, text] : subtitles) {
        m.subtitle[lang] = text;
    }
    m.title.try_emplace("en", "");
    m.subtitle.try_emplace("en", "");
    const auto number = [](std::string_view text, double& out) {
        // libc++ on iOS and PS5 has no floating-point std::from_chars.
        const std::string digits(text);
        char* end = nullptr;
        const double value = std::strtod(digits.c_str(), &end);
        if (end == digits.c_str()) {
            return false;
        }
        out = value;
        return true;
    };
    const auto to_path = [](std::string_view text) { return fs::path(std::u8string(text.begin(), text.end())); };
    size_t start = 0;
    while (start <= browse.size()) {
        const size_t end = std::min(browse.find('\x1e', start), browse.size());
        const std::string_view item(browse.data() + start, end - start);
        const size_t sep = item.find('\x1f');
        if (sep == std::string_view::npos) {
            return std::nullopt;
        }
        const std::string_view key = item.substr(0, sep), value = item.substr(sep + 1);
        if (key == "genre") {
            m.genre = value;
        } else if (key == "wave") {
            m.wave = to_path(value);
        } else if (key == "preimage") {
            m.preimage = to_path(value);
        } else if (key == "bgmovie") {
            m.bgmovie = to_path(value);
        } else if (key == "movieoffset") {
            number(value, m.movieoffset);
        } else if (key == "scene") {
            m.scene_preset = value;
        } else if (key == "demostart") {
            number(value, m.demostart);
        } else if (key == "bpm") {
            number(value, m.bpm);
        } else if (key == "offset") {
            number(value, m.offset);
        } else if (key == "sfd") {
            m.subtitle_full_display = value == "1";
        } else if (key == "atitle") {
            m.audio_tagged_title = value;
        } else if (key == "exn") {
            ex.new_audio = value == "1";
        } else if (key == "exo") {
            ex.old_audio = value == "1";
        } else if (key == "exl") {
            ex.limited_time = value == "1";
        } else if (key == "diff") {
            difficulty_name = value;
        } else if (key.starts_with('c')) {
            int course = 0;
            if (std::from_chars(key.data() + 1, key.data() + key.size(), course).ec != std::errc{}) {
                return std::nullopt;
            }
            CourseData data;
            const size_t a = value.find('|'), b = value.rfind('|');
            if (a == std::string_view::npos || a == b || !number(value.substr(0, a), data.level)) {
                return std::nullopt;
            }
            data.is_branching = value.substr(a + 1, b - a - 1) == "1";
            data.papamama = value.substr(b + 1) == "1";
            m.course_data[course] = std::move(data);
        }
        start = end + 1;
    }
    if (m.course_data.empty() && is_osu(path)) {
        return std::nullopt;
    }
    SongParser parser;
    parser.metadata = std::move(m);
    parser.ex_data = ex;
    parser.file_path = path;
    parser.from_cache = true;
    parser.cached_difficulty_name = std::move(difficulty_name);
    return parser;
}
