#include "song_files.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <format>
#include <fstream>
#include <span>
#include <sstream>

#include "../libs/encoding.h"
#include "../libs/file/config.h"
#include "../libs/file/filesystem.h"
#include "../libs/file/scores.h"
#include "../libs/gfx/camera_utils.h"
#include "../libs/gfx/color_utils.h"
#include "../libs/gfx/text.h"
#include "../libs/global_data.h"
#include "../libs/input/input.h"
#include "../libs/network/online_songs.h"
#include "../libs/parsers/song_parser.h"
#include "../libs/song_library_loader.h"
#include "../objects/song_select/file_navigator/navigator.h"
#include "../objects/song_select/file_navigator/text_layout.h"

namespace fs = std::filesystem;

namespace {
    enum class FieldKind {
        TEXT,
        COLOR,
        GENRE,
        COLLECTION,
    };
    struct BoxField {
        const char* key;
        const char* label;
        FieldKind kind = FieldKind::TEXT;
    };

    constexpr std::array<BoxField, 25> kBoxFields{{
        {"#TITLE:", "Title"},
        {"#TITLEEN:", "Title (EN)"},
        {"#TITLEJA:", "Title (JA)"},
        {"#TITLEZH:", "Title (ZH)"},
        {"#TITLEKO:", "Title (KO)"},
        {"#GENRE:", "Genre", FieldKind::GENRE},
        {"#COLLECTION:", "Collection", FieldKind::COLLECTION},
        {"#BOXCOLOR:", "Box colour", FieldKind::COLOR},
        {"#BACKCOLOR:", "Back colour", FieldKind::COLOR},
        {"#FORECOLOR:", "Outline colour", FieldKind::COLOR},
        {"#BOXEXPLANATION1:", "Explanation 1"},
        {"#BOXEXPLANATION2:", "Explanation 2"},
        {"#BOXEXPLANATION3:", "Explanation 3"},
        {"#BOXEXPLANATIONEN1:", "Explanation 1 (EN)"},
        {"#BOXEXPLANATIONEN2:", "Explanation 2 (EN)"},
        {"#BOXEXPLANATIONEN3:", "Explanation 3 (EN)"},
        {"#BOXEXPLANATIONJA1:", "Explanation 1 (JA)"},
        {"#BOXEXPLANATIONJA2:", "Explanation 2 (JA)"},
        {"#BOXEXPLANATIONJA3:", "Explanation 3 (JA)"},
        {"#BOXEXPLANATIONZH1:", "Explanation 1 (ZH)"},
        {"#BOXEXPLANATIONZH2:", "Explanation 2 (ZH)"},
        {"#BOXEXPLANATIONZH3:", "Explanation 3 (ZH)"},
        {"#BOXEXPLANATIONKO1:", "Explanation 1 (KO)"},
        {"#BOXEXPLANATIONKO2:", "Explanation 2 (KO)"},
        {"#BOXEXPLANATIONKO3:", "Explanation 3 (KO)"},
    }};
    constexpr const char* kVersionSortUrl = "https://ese.tjadataba.se/Yonokid/ESE-Version-Sorting/archive/master.zip";
    constexpr const char* kVersionSortFolder = "ESE-Version-Sorting";
    constexpr const char* kVersionSortRoot = "ESE";

    constexpr int kTitleField = 0;
    constexpr int kForeColorField = 9;
    constexpr int kExplanationField = 10;

    struct FormRow {
        const char* label;
        int field;
        bool localized = false;
    };
    constexpr std::array<FormRow, 9> kFormRows{{
        {"Title", kTitleField, true},
        {"Genre", 5},
        {"Collection", 6},
        {"Box colour", 7},
        {"Back colour", 8},
        {"Outline colour", kForeColorField},
        {"Explanation 1", kExplanationField, true},
        {"Explanation 2", kExplanationField + 1, true},
        {"Explanation 3", kExplanationField + 2, true},
    }};

    constexpr std::array<const char*, 5> kLanguages{"Default", "EN", "JA", "ZH", "KO"};

    int field_for(int row, int language) {
        const FormRow& r = kFormRows[row];
        if (!r.localized || language == 0) {
            return r.field;
        }
        if (r.field == kTitleField) {
            return kTitleField + language;
        }
        return kExplanationField + 3 + (language - 1) * 3 + (r.field - kExplanationField);
    }

    int row_for(int field) {
        for (int row = 0; row < std::ssize(kFormRows); row++) {
            for (int language = 0; language < std::ssize(kLanguages); language++) {
                if (field_for(row, language) == field) {
                    return row;
                }
            }
        }
        return 0;
    }

    constexpr std::array<const char*, 15> kGenres{
        "",     "TUTORIAL", "J-POP",       "ANIME",    "CHILDREN", "VOCALOID", "VARIETY",   "CLASSICAL",
        "GAME", "NAMCO",    "RECOMMENDED", "FAVORITE", "RECENT",   "DAN",      "DIFFICULTY"};
    constexpr std::array<const char*, 9> kCollections{
        "", "NEW", "RECENT", "FAVORITE", "DIFFICULTY", "RECOMMENDED", "SEARCH", "PLAY_COUNT", "COLLAB"};

    const Color kBackground{30, 30, 30, 255};
    const Color kPanel{48, 48, 48, 255};
    const Color kRowSelected{90, 70, 30, 255};
    const Color kButton{70, 70, 70, 255};
    const Color kDim{0, 0, 0, 170};

    std::string to_utf8(const fs::path& path) {
        const auto s = path.u8string();
        return {s.begin(), s.end()};
    }

    fs::path from_utf8(const std::string& s) {
        return fs::path(std::u8string(s.begin(), s.end()));
    }

    fs::path strip_trailing_separator(const fs::path& path) {
        return path.filename().empty() && path.has_parent_path() ? path.parent_path() : path;
    }

    std::string lower(std::string s) {
        std::ranges::transform(s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    }

    std::string trim(const std::string& s) {
        const auto first = s.find_first_not_of(" \t");
        if (first == std::string::npos) {
            return {};
        }
        return s.substr(first, s.find_last_not_of(" \t") - first + 1);
    }

    bool is_list_name(const fs::path& path) {
        return to_utf8(path.filename()).starts_with("song_list") && path.extension() == ".txt";
    }

    bool valid_name(const std::string& name) {
        return !name.empty() && name != "." && name != ".." && name.find_first_of("/\\") == std::string::npos;
    }

    // A box title as a folder name on every filesystem the game runs on.
    std::string folder_name_for(const std::string& title) {
        std::string name;
        for (char c : title) {
            const bool bad = static_cast<unsigned char>(c) < 0x20 || std::string_view("<>:\"/\\|?*").contains(c);
            name += bad ? '_' : c;
        }
        while (!name.empty() && (name.back() == '.' || name.back() == ' ')) {
            name.pop_back();
        }
        return name.empty() ? "New Box" : name;
    }

    // `path`, or "stem (n).ext" for the first n that is free.
    fs::path unique_path(const fs::path& path) {
        std::error_code ec;
        if (!fs::exists(path, ec)) {
            return path;
        }
        const std::string stem = to_utf8(path.stem());
        const std::string ext = to_utf8(path.extension());
        for (int n = 2;; n++) {
            fs::path candidate = path.parent_path() / from_utf8(std::format("{} ({}){}", stem, n, ext));
            if (!fs::exists(candidate, ec)) {
                return candidate;
            }
        }
    }

    bool is_within(const fs::path& path, const fs::path& folder) {
        std::error_code ec;
        const fs::path rel = fs::weakly_canonical(path, ec).lexically_relative(fs::weakly_canonical(folder, ec));
        return !rel.empty() && *rel.begin() != "..";
    }

    std::vector<std::string> read_box_def_lines(const fs::path& folder) {
        std::ifstream file(folder / "box.def", std::ios::binary);
        if (!file) {
            return {};
        }
        std::stringstream buffer;
        buffer << file.rdbuf();
        std::string text = utf8_from_utf8_or_sjis(buffer.str());
        if (text.starts_with("\xEF\xBB\xBF")) {
            text.erase(0, 3);
        }
        std::vector<std::string> lines;
        std::istringstream stream(text);
        for (std::string line; std::getline(stream, line);) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            lines.push_back(line);
        }
        return lines;
    }

    int field_of(const std::string& line) {
        for (int i = 0; i < std::ssize(kBoxFields); i++) {
            if (line.starts_with(kBoxFields[i].key)) {
                return i;
            }
        }
        return -1;
    }

    std::vector<std::string> read_box_fields(const fs::path& folder) {
        std::vector<std::string> values(kBoxFields.size());
        for (const std::string& raw : read_box_def_lines(folder)) {
            const std::string line = trim(raw);
            if (const int field = field_of(line); field >= 0) {
                values[field] = line.substr(std::string_view(kBoxFields[field].key).size());
            }
        }
        return values;
    }

    // Writes the form's directives (empty ones left out), then every line the form does not cover;
    // UTF-8 with a BOM.
    bool write_box_def(const fs::path& folder, const std::vector<std::string>& values) {
        std::vector<std::string> lines;
        for (int i = 0; i < std::ssize(kBoxFields); i++) {
            if (!trim(values[i]).empty()) {
                lines.push_back(kBoxFields[i].key + values[i]);
            }
        }
        for (std::string& line : read_box_def_lines(folder)) {
            if (!trim(line).empty() && field_of(trim(line)) < 0) {
                lines.push_back(std::move(line));
            }
        }
        const fs::path target = folder / "box.def";
        const fs::path temporary = folder / "box.def.tmp";
        std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
        file << "\xEF\xBB\xBF";
        for (const std::string& line : lines) {
            file << line << "\r\n";
        }
        file.close();
        std::error_code ec;
        if (!file) {
            fs::remove(temporary, ec);
            return false;
        }
        fs::rename(temporary, target, ec);
        if (ec) {
            const fs::path aside = folder / "box.def.old";
            std::error_code ignored;
            fs::remove(aside, ignored);
            fs::rename(target, aside, ignored);
            fs::rename(temporary, target, ec);
            if (ec) {
                fs::rename(aside, target, ignored);
                fs::remove(temporary, ignored);
            } else {
                fs::remove(aside, ignored);
            }
        }
        return !ec;
    }

    // The colours of a #BOXCOLOR / #BACKCOLOR list (or one #FORECOLOR); nullopt when any is malformed.
    std::optional<std::vector<Color>> parse_colors(const std::string& value, bool single) {
        std::vector<Color> colors;
        std::istringstream stream(value);
        try {
            for (std::string part; std::getline(stream, part, ',');) {
                colors.push_back(parse_hex_color(trim(part)));
            }
        } catch (const std::invalid_argument&) {
            return std::nullopt;
        }
        if (colors.empty() || (single && colors.size() > 1)) {
            return std::nullopt;
        }
        return colors;
    }

    std::span<const char* const> choices_of(FieldKind kind) {
        return kind == FieldKind::GENRE ? std::span<const char* const>(kGenres)
                                        : std::span<const char* const>(kCollections);
    }

    bool hit(const Rect& r, Vec2 p) {
        return p.x >= r.x && p.x < r.x + r.width && p.y >= r.y && p.y < r.y + r.height;
    }

    bool ctrl_down() {
        return key_down(SDL_SCANCODE_LCTRL) || key_down(SDL_SCANCODE_RCTRL);
    }

    enum PadButton {
        PAD_NONE = 0,
        PAD_UP = 1,
        PAD_RIGHT = 2,
        PAD_DOWN = 3,
        PAD_LEFT = 4,
        PAD_EAST = 6,
        PAD_SOUTH = 7,
        PAD_L1 = 9,
        PAD_R1 = 11,
        PAD_START = 15,
        PAD_TOUCHPAD = 18,
    };

    // Drains every buffered press, so an unused button cannot fire later in a dialog.
    int take_pad_button() {
        int pressed = PAD_NONE;
        for (int button = PAD_UP; button <= PAD_TOUCHPAD; button++) {
            if (check_key_pressed(10000 + button)) {
                pressed = button;
            }
        }
        return pressed == PAD_TOUCHPAD ? PAD_EAST : pressed;
    }
} // namespace

void SongFilesScreen::on_screen_start() {
    // no Screen::on_screen_start(): the screen draws without skin textures or sounds
    view = View::ROOTS;
    modal = Modal::NONE;
    clip.reset();
    changed = roots_changed = exit_requested = false;
    drag_last.reset();
    pad_used = false;
    pad_focus = Action::OPEN;
    modal_focus.reset();
    cursor = 0;
    scroll = 0.0f;
    info("");
    list();
    show_cursor();
    screen_init = true;
}

Screens SongFilesScreen::on_screen_end(Screens next_screen) {
    job_stop.request_stop();
    if (job.valid()) {
        job.get();
    }
    if (modal == Modal::RENAME || modal == Modal::BOX) {
        set_keyboard_visible(false);
    }
    hide_cursor();
    if (roots_changed) {
        save_config(*global_data.config);
    }
    if (changed) {
        navigator.reset_library();
    }
    entries.clear();
    return Screen::on_screen_end(next_screen);
}

Rect SongFilesScreen::list_rect() const {
    const float top = list_top;
    return {20.0f * s(), top, tex.screen_width - 40.0f * s(), 660.0f * s() - top};
}

const SongFilesScreen::Entry* SongFilesScreen::selected() const {
    return cursor >= 0 && cursor < std::ssize(entries) ? &entries[cursor] : nullptr;
}

bool SongFilesScreen::can_paste() const {
    std::error_code ec;
    return view == View::FOLDER && clip && fs::exists(*clip, ec);
}

void SongFilesScreen::info(std::string text) {
    status = std::move(text);
    status_error = false;
}

void SongFilesScreen::fail(std::string text) {
    status = std::move(text);
    status_error = true;
}

void SongFilesScreen::list(const std::optional<fs::path>& select) {
    entries.clear();
    if (view == View::ROOTS) {
        const auto& manifests = global_data.config->paths.song_manifests;
        for (const fs::path& path : global_data.config->paths.tja_path) {
            const auto manifest = std::ranges::find(manifests, path, &online_songs::Manifests::value_type::second);
            Entry entry{.path = path, .name = to_utf8(path), .dir = true};
            if (manifest != manifests.end()) {
                entry.online = true;
                entry.url = manifest->first;
                entry.title = online_songs::title(path);
                entry.name = entry.title.empty() ? entry.url : entry.title;
            }
            entries.push_back(std::move(entry));
        }
    } else if (view == View::LIST) {
        for (const SongListEntry& song : read_song_list(list_path)) {
            std::string name = song.title;
            if (name.empty()) { // synced account lists hold only hashes
                const auto path = scores_manager.get_path_by_hash(song.hash);
                name = path ? to_utf8(path->stem()) : song.hash;
            }
            if (!song.subtitle.empty()) {
                name += "  " + song.subtitle;
            }
            entries.push_back({.path = list_path, .name = std::move(name)});
        }
    } else {
        std::error_code ec;
        for (fs::directory_iterator it(cwd, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end;
             it.increment(ec)) {
            std::error_code entry_ec;
            Entry entry{.path = it->path(), .name = to_utf8(it->path().filename()), .dir = it->is_directory(entry_ec)};
            if (entry.name.starts_with('.') || (view == View::PICK && !entry.dir)) {
                continue;
            }
            entry.box = entry.dir && fs::exists(entry.path / "box.def", entry_ec);
            entry.chart = !entry.dir && is_library_song_file(entry.path);
            if (view == View::ADD && !entry.dir && entry.path.extension() != ".tja" &&
                entry.path.extension() != ".osu") {
                continue;
            }
            entries.push_back(std::move(entry));
        }
        if (ec) {
            fail("Cannot read " + to_utf8(cwd) + ": " + ec.message());
        }
        std::ranges::sort(entries, [](const Entry& a, const Entry& b) {
            if (a.dir != b.dir) {
                return a.dir;
            }
            return lower(a.name) < lower(b.name);
        });
    }
    std::error_code ec;
    if (clip && !fs::exists(*clip, ec)) {
        clip.reset();
    }
    if (select) {
        const auto found = std::ranges::find(entries, *select, &Entry::path);
        cursor = found == entries.end() ? cursor : static_cast<int>(found - entries.begin());
    }
    move_cursor(cursor);
}

void SongFilesScreen::enter(const fs::path& path) {
    cwd = strip_trailing_separator(path);
    cursor = 0;
    scroll = 0.0f;
    list();
}

void SongFilesScreen::open_list(const fs::path& file) {
    view = View::LIST;
    list_path = file;
    cwd = file.parent_path();
    cursor = 0;
    scroll = 0.0f;
    list();
}

void SongFilesScreen::add_to_list(const fs::path& chart) {
    SongListEntry song;
    try {
        SongParser parser(chart);
        const auto& meta = parser.metadata;
        song.title = song_list_title(meta);
        song.subtitle = localized_text(meta.subtitle, "en", LocalizedTextFallback::ENGLISH_OR_FIRST);
        // hashes are made on first use, so a chart never opened in song select may have none yet
        auto hashes = scores_manager.get_hashes(chart);
        for (const auto& [course, data] : meta.course_data) {
            if (course >= 0 && course < std::ssize(hashes) && hashes[course].empty()) {
                hashes[course] = parser.get_diff_hash(course);
            }
        }
        scores_manager.add_path_binding(chart, hashes);
        song.hash = scores_manager.get_single_hash(chart);
    } catch (const std::exception& e) {
        spdlog::warn("Cannot read {}: {}", to_utf8(chart), e.what());
    }
    if (song.hash.empty()) {
        fail("Cannot read " + to_utf8(chart.filename()));
        return;
    }
    auto songs = read_song_list(list_path);
    if (std::ranges::contains(songs, song.key(), &SongListEntry::key)) {
        info(song.title + " is already in the list");
        return;
    }
    info("Added " + song.title);
    songs.push_back(std::move(song));
    queue_song_list_write(list_path, songs);
    changed = true;
}

// Moves the selected song to row `to`, or takes it out when `to` is -1.
void SongFilesScreen::edit_list(int to) {
    auto songs = read_song_list(list_path);
    if (cursor >= std::ssize(songs) || to >= std::ssize(songs)) {
        return;
    }
    if (to < 0) {
        songs.erase(songs.begin() + cursor);
    } else {
        std::swap(songs[cursor], songs[to]);
        cursor = to;
    }
    queue_song_list_write(list_path, songs);
    changed = true;
    list();
}

void SongFilesScreen::go_up() {
    const fs::path from = cwd;
    if (view == View::LIST) {
        view = View::FOLDER;
        enter(cwd);
        list(list_path);
        return;
    }
    if (view == View::FOLDER && cwd == root) {
        view = View::ROOTS;
        const auto& roots = global_data.config->paths.tja_path;
        const auto found =
            std::ranges::find_if(roots, [&](const fs::path& p) { return strip_trailing_separator(p) == root; });
        cursor = static_cast<int>(found - roots.begin());
        list();
        return;
    }
    if (!cwd.has_parent_path() || cwd.parent_path() == cwd) {
        return;
    }
    enter(cwd.parent_path());
    list(from);
}

void SongFilesScreen::move_cursor(int row) {
    cursor = std::clamp(row, 0, std::max(0, static_cast<int>(entries.size()) - 1));
    const Rect area = list_rect();
    const float top = cursor * row_height();
    if (top < scroll) {
        scroll = top;
    } else if (top + row_height() > scroll + area.height) {
        scroll = top + row_height() - area.height;
    }
    clamp_scroll();
}

void SongFilesScreen::clamp_scroll() {
    const float max_scroll = std::max(0.0f, entries.size() * row_height() - list_rect().height);
    scroll = std::clamp(scroll, 0.0f, max_scroll);
}

void SongFilesScreen::layout_toolbar() {
    const Entry* sel = selected();
    std::vector<std::pair<std::string, Action>> items;
    switch (view) {
    case View::ROOTS:
        if (sel) {
            items.emplace_back("Open", Action::OPEN);
        }
        items.emplace_back("Add root", Action::ADD_ROOT);
        if (sel) {
            items.emplace_back("Remove root", Action::REMOVE_ROOT);
        }
        if (sel && sel->online) {
            items.emplace_back("Download all", Action::DOWNLOAD_ALL);
        }
        if (sel && sel->online && sel->title == kVersionSortRoot) {
            std::error_code ec;
            const bool installed = fs::exists(sel->path / kVersionSortFolder, ec);
            items.emplace_back(installed ? "Update Version Sort" : "Get Version Sort", Action::VERSION_SORT);
        }
        if (sel && cursor > 0) {
            items.emplace_back("Move up", Action::MOVE_ROOT_UP);
        }
        if (sel && cursor < std::ssize(entries) - 1) {
            items.emplace_back("Move down", Action::MOVE_ROOT_DOWN);
        }
        items.emplace_back("Exit", Action::EXIT);
        break;
    case View::FOLDER: {
        items.emplace_back("Up", Action::UP);
        if (sel && (sel->dir || is_list_name(sel->path))) {
            items.emplace_back("Open", Action::OPEN);
        }
        items.emplace_back("New box", Action::NEW_BOX);
        std::error_code list_ec;
        if (!fs::exists(cwd / "song_list.txt", list_ec)) {
            items.emplace_back("New song list", Action::NEW_LIST);
        }
        if (sel && sel->dir) {
            items.emplace_back("Edit box", Action::EDIT_BOX);
        }
        if (sel) {
            items.emplace_back("Rename", Action::RENAME);
            items.emplace_back("Delete", Action::REMOVE);
            items.emplace_back("Cut", Action::CUT);
            items.emplace_back("Copy", Action::COPY);
        }
        if (can_paste()) {
            items.emplace_back("Paste", Action::PASTE);
        }
        items.emplace_back("Exit", Action::EXIT);
        break;
    }
    case View::LIST:
        items.emplace_back("Up", Action::UP);
        items.emplace_back("Add songs", Action::ADD_SONGS);
        if (sel) {
            items.emplace_back("Remove", Action::REMOVE);
        }
        if (sel && cursor > 0) {
            items.emplace_back("Move up", Action::MOVE_ROOT_UP);
        }
        if (sel && cursor < std::ssize(entries) - 1) {
            items.emplace_back("Move down", Action::MOVE_ROOT_DOWN);
        }
        items.emplace_back("Exit", Action::EXIT);
        break;
    case View::ADD:
        items.emplace_back("Up", Action::UP);
        if (sel && sel->dir) {
            items.emplace_back("Open", Action::OPEN);
        } else if (sel) {
            items.emplace_back("Add song", Action::ADD_HERE);
        }
        items.emplace_back("Done", Action::EXIT);
        break;
    case View::PICK:
        items.emplace_back("Up", Action::UP);
        if (sel) {
            items.emplace_back("Open", Action::OPEN);
        }
        items.emplace_back("Add this folder", Action::ADD_HERE);
        items.emplace_back("Cancel", Action::EXIT);
        break;
    }

    toolbar.clear();
    const float size = 22.0f * s();
    const float height = 40.0f * s();
    const float gap = 8.0f * s();
    float x = 20.0f * s();
    float y = 64.0f * s();
    for (auto& [label, action] : items) {
        const Font font = font_manager.get_font(label, static_cast<int>(size));
        const float width = measure_text_ex(font, label.c_str(), size, 1.0f).x + 28.0f * s();
        if (x + width > tex.screen_width - 20.0f * s()) {
            x = 20.0f * s();
            y += height + gap;
        }
        toolbar.push_back({std::move(label), action, {x, y, width, height}});
        x += width + gap;
    }
    list_top = y + height + 12.0f * s();
}

void SongFilesScreen::layout_modal() {
    modal_buttons.clear();
    const float cx = tex.screen_width / 2.0f;
    const float width = 140.0f * s();
    const float height = 44.0f * s();
    const float y = modal == Modal::BOX ? 612.0f * s() : 440.0f * s();
    const char* ok = modal == Modal::CONFIRM ? "Yes" : modal == Modal::BOX ? "Save" : "OK";
    modal_buttons.push_back({ok, Action::MODAL_OK, {cx - width - 10.0f * s(), y, width, height}});
    modal_buttons.push_back(
        {modal == Modal::CONFIRM ? "No" : "Cancel", Action::MODAL_CANCEL, {cx + 10.0f * s(), y, width, height}});
}

Rect SongFilesScreen::box_rows_rect() const {
    return {tex.screen_width / 2.0f - 470.0f * s(), 110.0f * s(), 940.0f * s(), 490.0f * s()};
}

Rect SongFilesScreen::language_rect(int option) const {
    const Rect area = box_rows_rect();
    const float width = 200.0f * s();
    const float height = 40.0f * s();
    return {area.x + area.width - width, 52.0f * s() + option * height, width, height};
}

std::string& SongFilesScreen::box_value(int row) {
    return box_values[field_for(row, box_language)];
}

void SongFilesScreen::set_language(int language) {
    box_language = language;
    language_open = false;
    set_keyboard_visible(false);
}

void SongFilesScreen::box_select(int row) {
    box_row = std::clamp(row, 0, static_cast<int>(kFormRows.size()) - 1);
    const Rect area = box_rows_rect();
    const float top = box_row * box_row_height();
    if (top < box_scroll) {
        box_scroll = top;
    } else if (top + box_row_height() > box_scroll + area.height) {
        box_scroll = top + box_row_height() - area.height;
    }
}

void SongFilesScreen::scroll_box(float dy) {
    const float max_scroll = std::max(0.0f, kFormRows.size() * box_row_height() - box_rows_rect().height);
    box_scroll = std::clamp(box_scroll + dy, 0.0f, max_scroll);
}

void SongFilesScreen::cycle_choice(int step) {
    const FieldKind kind = kBoxFields[kFormRows[box_row].field].kind;
    if (kind != FieldKind::GENRE && kind != FieldKind::COLLECTION) {
        return;
    }
    const auto choices = choices_of(kind);
    std::string& value = box_value(box_row);
    const auto found = std::ranges::find_if(choices, [&](const char* c) { return lower(c) == lower(trim(value)); });
    const int count = static_cast<int>(choices.size());
    const int index = found == choices.end() ? 0 : static_cast<int>(found - choices.begin());
    value = choices[(index + step + count) % count];
}

bool SongFilesScreen::save_box() {
    const std::string title = trim(box_values[kTitleField]);
    if (modal_target.empty() && title.empty()) {
        fail("A new box needs a title");
        box_language = 0;
        box_select(row_for(kTitleField));
        return false;
    }
    for (int i = 0; i < std::ssize(kBoxFields); i++) {
        if (kBoxFields[i].kind == FieldKind::COLOR && !trim(box_values[i]).empty() &&
            !parse_colors(box_values[i], i == kForeColorField)) {
            fail(std::string(kBoxFields[i].label) + ": use #RRGGBB" +
                 (i == kForeColorField ? "" : ", comma separated"));
            box_select(row_for(i));
            return false;
        }
    }
    std::error_code ec;
    fs::path folder = modal_target;
    if (folder.empty()) {
        folder = unique_path(cwd / from_utf8(folder_name_for(title)));
        if (!fs::create_directory(folder, ec)) {
            fail("Cannot create folder: " + ec.message());
            return false;
        }
    }
    if (!write_box_def(folder, box_values)) {
        fail("Cannot write " + to_utf8(folder / "box.def"));
        return false;
    }
    changed = true;
    info("Saved box " + to_utf8(folder.filename()));
    list(folder);
    return true;
}

void SongFilesScreen::open_box_modal(const fs::path& folder) {
    modal = Modal::BOX;
    modal_target = folder;
    box_values = folder.empty() ? std::vector<std::string>(kBoxFields.size()) : read_box_fields(folder);
    box_row = 0;
    box_language = 0;
    language_open = false;
    box_scroll = 0.0f;
    info("");
    set_keyboard_visible(true, box_value(box_row));
}

void SongFilesScreen::start_job(std::function<std::string()> work, std::string done, std::string label,
                                bool marks_changed) {
    job_done = std::move(done);
    job_label = std::move(label);
    job_marks_changed = marks_changed;
    job = std::async(std::launch::async, std::move(work));
}

void SongFilesScreen::paste() {
    const fs::path src = *clip;
    const bool cut = clip_cut;
    const fs::path dir = cwd;
    std::error_code ec;
    if (cut && src.parent_path() == dir) {
        info(to_utf8(src.filename()) + " is already here");
        return;
    }
    if (fs::is_directory(src, ec) && is_within(dir, src)) {
        fail("Cannot paste a folder into itself");
        return;
    }
    const fs::path dst = unique_path(dir / src.filename());
    if (cut) {
        clip.reset();
    }
    start_job(
        [src, dst, cut] {
            std::error_code ec;
            if (cut) {
                fs::rename(src, dst, ec);
                if (ec == std::errc::cross_device_link) {
                    ec.clear();
                    fs::copy(src, dst, fs::copy_options::recursive, ec);
                    if (!ec) {
                        fs::remove_all(src, ec);
                    }
                }
            } else {
                fs::copy(src, dst, fs::copy_options::recursive, ec);
            }
            return ec ? "Paste failed: " + ec.message() : std::string();
        },
        "Pasted " + to_utf8(dst.filename()));
}

void SongFilesScreen::run(Action action) {
    if (action == Action::OPEN && view == View::ADD && selected() && !selected()->dir) {
        action = Action::ADD_HERE;
    }
    if (!std::ranges::contains(toolbar, action, &Button::action)) {
        return;
    }
    const Entry* sel = selected();
    auto& roots = global_data.config->paths.tja_path;
    std::error_code ec;
    switch (action) {
    case Action::UP:
        go_up();
        break;
    case Action::OPEN:
        if (view == View::FOLDER && !sel->dir) {
            open_list(sel->path);
        } else if (view != View::ROOTS) {
            enter(sel->path);
        } else if (fs::is_directory(sel->path, ec)) {
            view = View::FOLDER;
            root = strip_trailing_separator(sel->path);
            enter(root);
        } else {
            fail(sel->name + " does not exist");
        }
        break;
    case Action::NEW_BOX:
        open_box_modal({});
        break;
    case Action::EDIT_BOX:
        open_box_modal(sel->path);
        break;
    case Action::RENAME:
        modal = Modal::RENAME;
        modal_target = sel->path;
        input = sel->name;
        set_keyboard_visible(true, input);
        break;
    case Action::NEW_LIST:
        if (!std::ofstream(cwd / "song_list.txt")) {
            fail("Cannot create song_list.txt");
            break;
        }
        changed = true;
        open_list(cwd / "song_list.txt");
        break;
    case Action::ADD_SONGS:
        view = View::ADD;
        enter(cwd);
        break;
    case Action::REMOVE:
        if (view == View::LIST) {
            edit_list(-1);
            break;
        }
        modal = Modal::CONFIRM;
        confirm_action = Action::REMOVE;
        modal_target = sel->path;
        confirm_text = wrap_confirm("Delete " + sel->name + "? This cannot be undone.");
        break;
    case Action::REMOVE_ROOT:
        modal = Modal::CONFIRM;
        confirm_action = Action::REMOVE_ROOT;
        modal_target = sel->path;
        confirm_text = wrap_confirm("Remove " + sel->name + " from the song roots? Its files are kept.");
        break;
    case Action::DOWNLOAD_ALL:
        modal = Modal::CONFIRM;
        confirm_action = Action::DOWNLOAD_ALL;
        modal_target = sel->path;
        confirm_url = sel->url;
        confirm_text = wrap_confirm("Download every song of " + sel->name +
                                    "? This can take a long time and a lot of disk space. You can cancel it.");
        break;
    case Action::VERSION_SORT: {
        job_stop = std::stop_source();
        const fs::path target = sel->path / kVersionSortFolder;
        start_job(
            [target, stop = job_stop.get_token()] {
                return online_songs::install_archive(kVersionSortUrl, target, stop);
            },
            "Installed Version Sort in " + sel->name, "Downloading Version Sort...", true);
        break;
    }
    case Action::CANCEL_JOB:
        job_stop.request_stop();
        break;
    case Action::CUT:
    case Action::COPY:
        clip = sel->path;
        clip_cut = action == Action::CUT;
        info((clip_cut ? "Cut " : "Copied ") + sel->name + ": open a folder and paste");
        break;
    case Action::PASTE:
        paste();
        break;
    case Action::ADD_ROOT: {
        const fs::path first = roots.empty() ? fs::current_path(ec) : fs::absolute(roots.front(), ec);
        view = View::PICK;
        enter(roots.empty() ? first : strip_trailing_separator(first).parent_path());
        break;
    }
    case Action::ADD_HERE:
        if (view == View::ADD) {
            add_to_list(sel->path);
            break;
        }
        if (std::ranges::any_of(roots, [&](const fs::path& p) { return fs::equivalent(p, cwd, ec); })) {
            fail(to_utf8(cwd) + " is already a song root");
            break;
        }
        roots.push_back(cwd);
        roots_changed = changed = true;
        view = View::ROOTS;
        cursor = static_cast<int>(roots.size()) - 1;
        list();
        info("Added " + to_utf8(cwd));
        break;
    case Action::MOVE_ROOT_UP:
    case Action::MOVE_ROOT_DOWN: {
        const int other = cursor + (action == Action::MOVE_ROOT_UP ? -1 : 1);
        if (view == View::LIST) {
            edit_list(other);
            break;
        }
        std::swap(roots[cursor], roots[other]);
        roots_changed = changed = true;
        cursor = other;
        list();
        break;
    }
    case Action::EXIT:
        if (view == View::PICK) {
            view = View::ROOTS;
            list();
        } else if (view == View::ADD) {
            open_list(list_path);
        } else {
            exit_requested = true;
        }
        break;
    default:
        break;
    }
}

void SongFilesScreen::finish_modal(bool ok) {
    if (ok && modal == Modal::BOX && !save_box()) {
        return;
    }
    const Modal closed = modal;
    modal = Modal::NONE;
    modal_focus.reset();
    if (closed == Modal::RENAME || closed == Modal::BOX) {
        set_keyboard_visible(false);
    }
    clear_input_buffers();
    if (!ok) {
        return;
    }
    std::error_code ec;
    switch (closed) {
    case Modal::RENAME: {
        const std::string name = trim(input);
        if (!valid_name(name)) {
            fail("Invalid name: " + name);
            return;
        }
        const fs::path dst = modal_target.parent_path() / from_utf8(name);
        if (dst == modal_target) {
            return;
        }
        if (fs::exists(dst, ec) && !fs::equivalent(modal_target, dst, ec)) {
            fail(name + " already exists");
            return;
        }
        fs::rename(modal_target, dst, ec);
        if (ec) {
            fail("Rename failed: " + ec.message());
            return;
        }
        changed = true;
        info("Renamed to " + name);
        list(dst);
        return;
    }
    case Modal::BOX: // saved above
        return;
    case Modal::CONFIRM:
        if (confirm_action == Action::REMOVE_ROOT) {
            auto& paths = global_data.config->paths;
            std::erase(paths.tja_path, modal_target);
            std::erase_if(paths.song_manifests, [&](const auto& m) { return m.second == modal_target; });
            roots_changed = changed = true;
            info("Removed " + to_utf8(modal_target) + " from the song roots");
            list();
        } else if (confirm_action == Action::REMOVE) {
            start_job(
                [target = modal_target] {
                    std::error_code ec;
                    fs::remove_all(target, ec);
                    return ec ? "Delete failed: " + ec.message() : std::string();
                },
                "Deleted " + to_utf8(modal_target.filename()));
        } else if (confirm_action == Action::DOWNLOAD_ALL) {
            start_download_all();
        }
        return;
    case Modal::NONE:
        return;
    }
}

void SongFilesScreen::start_download_all() {
    job_stop = std::stop_source();
    job_progress = std::make_shared<online_songs::Progress>();
    start_job(
        [url = confirm_url, dir = modal_target, progress = job_progress, stop = job_stop.get_token()] {
            if (online_songs::fetch_all(url, dir, *progress, stop)) {
                return std::string();
            }
            return stop.stop_requested() ? std::string("Download cancelled; finished files are kept")
                                         : std::string("Some files could not be downloaded; try again");
        },
        "Every song is downloaded", "Checking the song list...", false);
}

void SongFilesScreen::tap(Vec2 world) {
    pad_used = false;
    if (modal != Modal::NONE) {
        for (const Button& b : modal_buttons) {
            if (!hit(b.rect, world)) {
                continue;
            }
            finish_modal(b.action == Action::MODAL_OK);
            return;
        }
        if (modal != Modal::BOX) {
            return;
        }
        if (language_open) {
            for (int i = 0; i < std::ssize(kLanguages); i++) {
                if (hit(language_rect(i + 1), world)) {
                    set_language(i);
                    return;
                }
            }
            language_open = false;
            return;
        }
        if (hit(language_rect(0), world)) {
            language_open = true;
            return;
        }
        const Rect area = box_rows_rect();
        if (!hit(area, world)) {
            return;
        }
        const int row = static_cast<int>((world.y - area.y + box_scroll) / box_row_height());
        if (row < 0 || row >= std::ssize(kFormRows)) {
            return;
        }
        const bool reselect = row == box_row;
        box_select(row);
        const FieldKind kind = kBoxFields[kFormRows[row].field].kind;
        if (kind == FieldKind::GENRE || kind == FieldKind::COLLECTION) {
            set_keyboard_visible(false);
            if (reselect) {
                cycle_choice(world.x < area.x + area.width * 0.6f ? -1 : 1);
            }
        } else {
            set_keyboard_visible(true, box_value(row));
        }
        return;
    }
    for (const Button& b : toolbar) {
        if (hit(b.rect, world)) {
            run(b.action);
            return;
        }
    }
    const Rect area = list_rect();
    if (!hit(area, world)) {
        return;
    }
    const int row = static_cast<int>((world.y - area.y + scroll) / row_height());
    if (row < 0 || row >= std::ssize(entries)) {
        return;
    }
    if (row == cursor) {
        run(Action::OPEN);
    } else {
        cursor = row;
    }
}

void SongFilesScreen::update_job_input() {
    toolbar.clear();
    if (!job_stop.stop_requested() && job_stop.stop_possible()) {
        const float size = 22.0f * s();
        const Font font = font_manager.get_font("Cancel", static_cast<int>(size));
        const float width = measure_text_ex(font, "Cancel", size, 1.0f).x + 28.0f * s();
        toolbar.push_back({"Cancel", Action::CANCEL_JOB, {20.0f * s(), 64.0f * s(), width, 40.0f * s()}});
        if (take_pad_button() == PAD_EAST || check_key_pressed(global_data.config->keys.back_key) ||
            key_pressed(SDL_SCANCODE_ESCAPE)) {
            run(Action::CANCEL_JOB);
        }
        if (mouse_pressed(SDL_BUTTON_LEFT)) {
            const Vec2 world =
                get_screen_to_world_2d(mouse_position(), compute_camera2d(tex.screen_width, tex.screen_height));
            if (hit(toolbar.front().rect, world)) {
                run(Action::CANCEL_JOB);
            }
        }
        if (const auto touch = take_touch_pointer_world();
            touch && touch_is_tap(*touch) && hit(toolbar.front().rect, touch->pos)) {
            run(Action::CANCEL_JOB);
        }
    }
    clear_input_buffers();
}

void SongFilesScreen::update_modal() {
    if (modal == Modal::CONFIRM) {
        if (key_pressed(SDL_SCANCODE_RETURN) || key_pressed(SDL_SCANCODE_KP_ENTER) || key_pressed(SDL_SCANCODE_Y)) {
            finish_modal(true);
        } else if (key_pressed(SDL_SCANCODE_ESCAPE) || key_pressed(SDL_SCANCODE_N) ||
                   check_key_pressed(global_data.config->keys.back_key)) {
            finish_modal(false);
        }
        return;
    }
    if (modal == Modal::BOX) {
        update_box_form();
        return;
    }
    const TextEditAction action = poll_text_edit(input);
    if (action != TextEditAction::None) {
        finish_modal(action == TextEditAction::Confirm);
    }
}

void SongFilesScreen::update_box_form() {
    if (ctrl_down() && key_pressed(SDL_SCANCODE_S)) {
        finish_modal(true);
        return;
    }
    if (ctrl_down() && key_pressed(SDL_SCANCODE_L)) {
        set_language((box_language + 1) % static_cast<int>(kLanguages.size()));
        return;
    }
    if (language_open && key_pressed(SDL_SCANCODE_ESCAPE)) {
        language_open = false;
        return;
    }
    const bool shift = key_down(SDL_SCANCODE_LSHIFT) || key_down(SDL_SCANCODE_RSHIFT);
    if (key_pressed(SDL_SCANCODE_UP) || (key_pressed(SDL_SCANCODE_TAB) && shift)) {
        box_select(box_row - 1);
        return;
    }
    if (key_pressed(SDL_SCANCODE_DOWN) || key_pressed(SDL_SCANCODE_TAB)) {
        box_select(box_row + 1);
        return;
    }
    const FieldKind kind = kBoxFields[kFormRows[box_row].field].kind;
    if (kind == FieldKind::GENRE || kind == FieldKind::COLLECTION) {
        if (key_pressed(SDL_SCANCODE_LEFT) || key_pressed(SDL_SCANCODE_RIGHT)) {
            cycle_choice(key_pressed(SDL_SCANCODE_LEFT) ? -1 : 1);
        } else if (key_pressed(SDL_SCANCODE_ESCAPE)) {
            finish_modal(false);
        } else if (key_pressed(SDL_SCANCODE_RETURN) || key_pressed(SDL_SCANCODE_KP_ENTER)) {
            box_select(box_row + 1);
        }
        return;
    }
    switch (poll_text_edit(box_value(box_row))) {
    case TextEditAction::Confirm:
        box_select(box_row + 1);
        break;
    case TextEditAction::Cancel:
        finish_modal(false);
        break;
    case TextEditAction::None:
        break;
    }
}

void SongFilesScreen::handle_keys() {
    const bool ctrl = ctrl_down();
    const int page = page_rows();
    const bool back = check_key_pressed(global_data.config->keys.back_key);
    if (back || key_pressed(SDL_SCANCODE_BACKSPACE)) {
        const bool leave = view == View::ROOTS || ((view == View::PICK || view == View::ADD) && back);
        run(leave ? Action::EXIT : Action::UP);
    } else if (ctrl && key_pressed(SDL_SCANCODE_UP)) {
        run(Action::MOVE_ROOT_UP);
    } else if (ctrl && key_pressed(SDL_SCANCODE_DOWN)) {
        run(Action::MOVE_ROOT_DOWN);
    } else if (key_pressed(SDL_SCANCODE_UP)) {
        move_cursor(cursor - 1);
    } else if (key_pressed(SDL_SCANCODE_DOWN)) {
        move_cursor(cursor + 1);
    } else if (key_pressed(SDL_SCANCODE_PAGEUP)) {
        move_cursor(cursor - page);
    } else if (key_pressed(SDL_SCANCODE_PAGEDOWN)) {
        move_cursor(cursor + page);
    } else if (key_pressed(SDL_SCANCODE_HOME)) {
        move_cursor(0);
    } else if (key_pressed(SDL_SCANCODE_END)) {
        move_cursor(static_cast<int>(entries.size()) - 1);
    } else if (ctrl && (key_pressed(SDL_SCANCODE_RETURN) || key_pressed(SDL_SCANCODE_KP_ENTER))) {
        run(Action::ADD_HERE);
    } else if (key_pressed(SDL_SCANCODE_RETURN) || key_pressed(SDL_SCANCODE_KP_ENTER)) {
        run(Action::OPEN);
    } else if (key_pressed(SDL_SCANCODE_F2)) {
        run(Action::RENAME);
    } else if (key_pressed(SDL_SCANCODE_DELETE)) {
        run(view == View::ROOTS ? Action::REMOVE_ROOT : Action::REMOVE);
    } else if (ctrl && key_pressed(SDL_SCANCODE_X)) {
        run(Action::CUT);
    } else if (ctrl && key_pressed(SDL_SCANCODE_C)) {
        run(Action::COPY);
    } else if (ctrl && key_pressed(SDL_SCANCODE_V)) {
        run(Action::PASTE);
    } else if (ctrl && key_pressed(SDL_SCANCODE_N)) {
        run(view == View::ROOTS ? Action::ADD_ROOT : Action::NEW_BOX);
    } else if (ctrl && key_pressed(SDL_SCANCODE_E)) {
        run(Action::EDIT_BOX);
    }
}

int SongFilesScreen::page_rows() const {
    return std::max(1, static_cast<int>(list_rect().height / row_height()) - 1);
}

// The toolbar button the gamepad confirms, -1 when none applies.
int SongFilesScreen::focused_button() const {
    for (const Action action : {pad_focus, Action::OPEN, Action::ADD_HERE}) {
        const auto found = std::ranges::find(toolbar, action, &Button::action);
        if (found != toolbar.end()) {
            return static_cast<int>(found - toolbar.begin());
        }
    }
    return -1;
}

int SongFilesScreen::focused_modal_button() const {
    return modal_focus.value_or(modal == Modal::CONFIRM ? 1 : 0);
}

void SongFilesScreen::handle_pad(int button) {
    const int focus = focused_button();
    const int count = static_cast<int>(toolbar.size());
    switch (button) {
    case PAD_UP:
    case PAD_DOWN:
        pad_focus = Action::OPEN;
        move_cursor(cursor + (button == PAD_UP ? -1 : 1));
        break;
    case PAD_L1:
    case PAD_R1:
        pad_focus = Action::OPEN;
        move_cursor(cursor + (button == PAD_L1 ? -page_rows() : page_rows()));
        break;
    case PAD_LEFT:
        pad_focus = toolbar[focus <= 0 ? count - 1 : focus - 1].action;
        break;
    case PAD_RIGHT:
        pad_focus = toolbar[(focus + 1) % count].action;
        break;
    case PAD_SOUTH:
        if (focus >= 0) {
            const View before = view;
            run(toolbar[focus].action);
            if (view != before) {
                pad_focus = Action::OPEN; // Done and Cancel share Exit's action
            }
        }
        break;
    case PAD_EAST:
        pad_focus = Action::OPEN;
        run(view == View::ROOTS ? Action::EXIT : Action::UP);
        break;
    default:
        break;
    }
}

void SongFilesScreen::handle_pad_modal(int button) {
    if (modal != Modal::BOX) {
        if (button == PAD_LEFT || button == PAD_RIGHT) {
            modal_focus = button == PAD_LEFT ? 0 : 1;
        } else if (button == PAD_SOUTH) {
            finish_modal(focused_modal_button() == 0);
        } else if (button == PAD_EAST) {
            finish_modal(false);
        }
        return;
    }
    const FieldKind kind = kBoxFields[kFormRows[box_row].field].kind;
    const int languages = static_cast<int>(kLanguages.size());
    switch (button) {
    case PAD_UP:
    case PAD_DOWN:
        set_keyboard_visible(false);
        box_select(box_row + (button == PAD_UP ? -1 : 1));
        break;
    case PAD_LEFT:
    case PAD_RIGHT:
        cycle_choice(button == PAD_LEFT ? -1 : 1);
        break;
    case PAD_L1:
    case PAD_R1:
        set_language((box_language + (button == PAD_L1 ? languages - 1 : 1)) % languages);
        break;
    case PAD_SOUTH:
        if (kind == FieldKind::GENRE || kind == FieldKind::COLLECTION) {
            cycle_choice(1);
        } else {
            set_keyboard_visible(true, box_value(box_row));
        }
        break;
    case PAD_START:
        finish_modal(true);
        break;
    case PAD_EAST:
        if (language_open) {
            language_open = false;
        } else {
            finish_modal(false);
        }
        break;
    default:
        break;
    }
}

const char* SongFilesScreen::pad_hint() const {
    switch (modal) {
    case Modal::NONE:
        return "D-pad: select row / button    L / R: page    Confirm: press button    Back: up";
    case Modal::BOX:
        return "D-pad: row / choice    L / R: language    Confirm: edit    Start: save    Back: cancel";
    default:
        return "D-pad: select button    Confirm: press button    Back: cancel";
    }
}

std::optional<Screens> SongFilesScreen::update() {
    if (auto result = Screen::update()) {
        return result;
    }
    if (!screen_init) {
        return std::nullopt;
    }
    if (job.valid()) {
        if (job.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            update_job_input();
            return std::nullopt;
        }
        const std::string error = job.get();
        job_progress.reset();
        job_stop = std::stop_source(std::nostopstate);
        changed = changed || job_marks_changed;
        error.empty() ? info(job_done) : fail(error);
        list();
    }

    layout_toolbar();
    const int pad = take_pad_button();
    pad_used = pad_used || pad != PAD_NONE;
    if (modal != Modal::NONE) {
        layout_modal();
        handle_pad_modal(pad);
        if (modal != Modal::NONE) {
            update_modal();
        }
    } else if (pad != PAD_NONE) {
        handle_pad(pad);
    } else {
        handle_keys();
    }

    if (mouse_pressed(SDL_BUTTON_LEFT)) {
        tap(get_screen_to_world_2d(mouse_position(), compute_camera2d(tex.screen_width, tex.screen_height)));
    }
    if (const float wheel = mouse_wheel(); wheel != 0.0f) {
        if (modal == Modal::BOX) {
            scroll_box(-wheel * box_row_height() * 3.0f);
        } else if (modal == Modal::NONE) {
            scroll -= wheel * row_height() * 3.0f;
            clamp_scroll();
        }
    }
    if (const auto touch = take_touch_pointer_world()) {
        if (touch->down) {
            if (drag_last && modal == Modal::NONE && hit(list_rect(), touch->start)) {
                scroll -= touch->pos.y - drag_last->y;
                clamp_scroll();
            } else if (drag_last && modal == Modal::BOX && hit(box_rows_rect(), touch->start)) {
                scroll_box(drag_last->y - touch->pos.y);
            }
            drag_last = touch->pos;
        } else {
            drag_last.reset();
            if (touch_is_tap(*touch)) {
                tap(touch->pos);
            }
        }
    }

    if (exit_requested) {
        return on_screen_end(Screens::SETTINGS);
    }
    return std::nullopt;
}

void SongFilesScreen::draw_text(const std::string& text, float x, float y, float size, Color color) const {
    const Font font = font_manager.get_font(text, static_cast<int>(size));
    draw_text_ex(font, text.c_str(), Vec2{x, y}, size, 1.0f, color);
}

void SongFilesScreen::draw_buttons(const std::vector<Button>& buttons, int focus) const {
    const float size = 22.0f * s();
    for (int i = 0; i < std::ssize(buttons); i++) {
        const Button& b = buttons[i];
        draw_rectangle(b.rect, kButton);
        draw_rectangle_lines_ex(b.rect, 2.0f * s(), i == focus ? Color::YELLOW : Color::GRAY);
        const Font font = font_manager.get_font(b.label, static_cast<int>(size));
        const Vec2 dim = measure_text_ex(font, b.label.c_str(), size, 1.0f);
        draw_text_ex(font, b.label.c_str(),
                     Vec2{b.rect.x + (b.rect.width - dim.x) / 2.0f, b.rect.y + (b.rect.height - dim.y) / 2.0f}, size,
                     1.0f, Color::WHITE);
    }
}

void SongFilesScreen::draw_box_form() const {
    const Rect area = box_rows_rect();
    const Rect panel{area.x - 20.0f * s(), 40.0f * s(), area.width + 40.0f * s(), 625.0f * s()};
    draw_rectangle(panel, kPanel);
    draw_rectangle_lines_ex(panel, 2.0f * s(), Color::LIGHTGRAY);
    draw_text(modal_target.empty() ? "New box" : "Edit box: " + to_utf8(modal_target.filename()), area.x, 56.0f * s(),
              28.0f * s(), Color::YELLOW);

    begin_scissor_mode(virtual_to_screen_x(area.x), virtual_to_screen_y(area.y),
                       virtual_to_screen_x(area.x + area.width) - virtual_to_screen_x(area.x),
                       virtual_to_screen_y(area.y + area.height) - virtual_to_screen_y(area.y));
    const float rh = box_row_height();
    const float label_width = 240.0f * s();
    const float size = 22.0f * s();
    for (int i = 0; i < std::ssize(kFormRows); i++) {
        const float y = area.y + i * rh - box_scroll;
        if (y + rh < area.y || y > area.y + area.height) {
            continue;
        }
        const FormRow& row = kFormRows[i];
        const int field_index = field_for(i, box_language);
        const BoxField& field = kBoxFields[field_index];
        const bool current = i == box_row;
        if (current) {
            draw_rectangle(Rect{area.x, y, area.width, rh}, kRowSelected);
        }
        const std::string label = row.localized && box_language > 0
                                      ? std::format("{} ({})", row.label, kLanguages[box_language])
                                      : std::string(row.label);
        draw_text(label, area.x + 10.0f * s(), y + 9.0f * s(), size, Color::LIGHTGRAY);
        const Rect box{area.x + label_width, y + 3.0f * s(), area.width - label_width - 6.0f * s(), rh - 6.0f * s()};
        draw_rectangle(box, kBackground);
        const std::string& value = box_values[field_index];
        const std::string& fallback = box_values[row.field];
        std::string shown = value;
        Color color = Color::WHITE;
        if (field.kind == FieldKind::GENRE || field.kind == FieldKind::COLLECTION) {
            shown = "<  " + (value.empty() ? std::string("(none)") : value) + "  >";
        } else if (current) {
            shown += '_';
        } else if (value.empty() && field_index != row.field && !fallback.empty()) {
            shown = fallback; // what the game shows for this language
            color = Color::GRAY;
        }
        draw_text(shown, box.x + 10.0f * s(), y + 9.0f * s(), size, color);
        if (field.kind == FieldKind::COLOR && !trim(value).empty()) {
            const auto colors = parse_colors(value, field_index == kForeColorField);
            if (!colors) {
                draw_text("invalid", box.x + box.width - 90.0f * s(), y + 9.0f * s(), size, Color::RED);
                continue;
            }
            const float swatch = rh - 14.0f * s();
            float sx = box.x + box.width - (swatch + 4.0f * s()) * static_cast<float>(colors->size());
            for (const Color& c : *colors) {
                draw_rectangle(Rect{sx, y + 7.0f * s(), swatch, swatch}, c);
                sx += swatch + 4.0f * s();
            }
        }
    }
    end_scissor_mode();
    draw_buttons(modal_buttons);

    std::vector<Button> language{
        {std::format("Language: {}  v", kLanguages[box_language]), Action::MODAL_OK, language_rect(0)}};
    if (language_open) {
        for (int i = 0; i < std::ssize(kLanguages); i++) {
            language.push_back({kLanguages[i], Action::MODAL_OK, language_rect(i + 1)});
        }
    }
    draw_buttons(language);
    if (language_open) {
        draw_rectangle_lines_ex(language_rect(box_language + 1), 2.0f * s(), Color::YELLOW);
    }
}

std::string SongFilesScreen::wrap_confirm(const std::string& text) const {
    return word_wrap(text, static_cast<int>(24.0f * s()), 1.0f, 540.0f * s());
}

void SongFilesScreen::draw_modal() const {
    draw_rectangle(0, 0, tex.screen_width, tex.screen_height, kDim);
    if (modal == Modal::BOX) {
        draw_box_form();
        return;
    }
    const Rect panel{tex.screen_width / 2.0f - 300.0f * s(), 200.0f * s(), 600.0f * s(), 310.0f * s()};
    draw_rectangle(panel, kPanel);
    draw_rectangle_lines_ex(panel, 2.0f * s(), Color::LIGHTGRAY);
    const float x = panel.x + 30.0f * s();
    const float size = 24.0f * s();
    if (modal == Modal::CONFIRM) {
        std::istringstream lines(confirm_text);
        float y = 230.0f * s();
        for (std::string line; std::getline(lines, line); y += size * 1.3f) {
            draw_text(line, x, y, size, Color::WHITE);
        }
    } else {
        draw_text("Rename", x, 220.0f * s(), 28.0f * s(), Color::YELLOW);
        draw_text("Name", x, 270.0f * s(), 20.0f * s(), Color::LIGHTGRAY);
        const Rect field{x, 296.0f * s(), panel.width - 60.0f * s(), 44.0f * s()};
        draw_rectangle(field, kBackground);
        draw_text(input + "_", field.x + 10.0f * s(), field.y + 9.0f * s(), size, Color::WHITE);
    }
    draw_buttons(modal_buttons, pad_used ? focused_modal_button() : -1);
}

void SongFilesScreen::draw() {
    draw_rectangle(0, 0, tex.screen_width, tex.screen_height, kBackground);
    const std::string heading = view == View::ROOTS  ? "Song roots"
                                : view == View::PICK ? "Pick a folder: " + to_utf8(cwd)
                                : view == View::LIST ? to_utf8(list_path)
                                : view == View::ADD  ? "Add songs: " + to_utf8(cwd)
                                                     : to_utf8(cwd);
    draw_text(heading, 20.0f * s(), 18.0f * s(), 28.0f * s(), Color::WHITE);
    draw_buttons(toolbar, pad_used && modal == Modal::NONE && !job.valid() ? focused_button() : -1);

    const Rect area = list_rect();
    draw_rectangle(area, kPanel);
    begin_scissor_mode(virtual_to_screen_x(area.x), virtual_to_screen_y(area.y),
                       virtual_to_screen_x(area.x + area.width) - virtual_to_screen_x(area.x),
                       virtual_to_screen_y(area.y + area.height) - virtual_to_screen_y(area.y));
    const float rh = row_height();
    const int first = static_cast<int>(scroll / rh);
    const int last = std::min(static_cast<int>(entries.size()), first + static_cast<int>(area.height / rh) + 2);
    for (int i = first; i < last; i++) {
        const Entry& e = entries[i];
        const float y = area.y + i * rh - scroll;
        if (i == cursor) {
            draw_rectangle(Rect{area.x, y, area.width, rh}, kRowSelected);
        }
        std::string label = e.name;
        Color color = Color::LIGHTGRAY;
        if (view == View::ROOTS) {
            std::error_code ec;
            label += e.online ? "  (online)" : "";
            label += fs::is_directory(e.path, ec) ? "" : "  (missing)";
            color = Color::WHITE;
        } else if (view == View::LIST) {
            color = Color::WHITE;
        } else if (e.dir) {
            label.insert(0, e.box ? "[BOX] " : "[DIR] ");
            color = e.box ? Color::YELLOW : Color::WHITE;
        } else if (e.chart) {
            color = Color::SKYBLUE;
        }
        if (clip && *clip == e.path) {
            label += clip_cut ? "  (cut)" : "  (copied)";
        }
        draw_text(label, area.x + 12.0f * s(), y + 6.0f * s(), 22.0f * s(), color);
    }
    end_scissor_mode();
    if (entries.empty()) {
        draw_text(view == View::ROOTS  ? "No song roots: add one"
                  : view == View::LIST ? "Empty list: add songs"
                                       : "Empty folder",
                  area.x + 12.0f * s(), area.y + 8.0f * s(), 22.0f * s(), Color::GRAY);
    }

    if (modal != Modal::NONE) {
        draw_modal();
    }
    std::string footer = status.empty() && pad_used ? pad_hint() : status;
    if (job.valid()) {
        footer = job_label;
        if (job_progress && job_progress->total > 0) {
            footer = std::format("Downloading {} / {} files", job_progress->done.load(), job_progress->total.load());
        }
        if (job_stop.stop_requested()) {
            footer = "Cancelling...";
        }
    }
    draw_text(footer, 20.0f * s(), 676.0f * s(), 22.0f * s(), status_error && !job.valid() ? Color::RED : Color::GRAY);
}
