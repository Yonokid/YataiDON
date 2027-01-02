#include "navigation_load.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <random>
#include <ranges>
#include <set>
#include <sstream>
#include <type_traits>
#include <utility>

#include "../../../libs/encoding.h"
#include "../../../libs/file/filesystem.h"
#include "../../../libs/file/scores.h"
#include "../../../libs/gfx/text.h"
#include "../../../libs/network/online_songs.h"
#include "../../../libs/notify.h"
#include "../../../libs/song_library.h"
#include "../../../libs/song_library_loader.h"
#include "color_utils.h"
#include "navigation_scan.h"
#ifdef SUPPORT_FUMEN
#include "../../../libs/optional/gen3.h"
#include "../../../libs/optional/gen4.h"
#endif

namespace ch = std::chrono;

static void prepare_folder_summaries(const LoadRequest& request, const std::stop_token& stop,
                                     const std::function<void(PreparedEntry)>& emit);

static std::unique_ptr<PreparedSong> make_song_box(const fs::path& path, const BoxDef& box_def, SongParser parser) {
    return std::make_unique<PreparedSong>(path, box_def, std::move(parser));
}

static std::unique_ptr<SongParser> parse_song(const fs::path& path) {
    try {
        if (platform_song_cache_use() != SongCacheUse::SCAN) {
            if (const auto cached = scores_manager.cached_song(path.string())) {
                if (auto parser =
                        SongParser::from_browse_data(path, cached->titles, cached->subtitles, cached->browse)) {
                    return std::make_unique<SongParser>(std::move(*parser));
                }
            }
        }
        auto parsed = std::make_unique<SongParser>(path);
        parsed->release_chart();
        return parsed;
    } catch (const std::exception& e) {
        spdlog::warn("Failed to parse {}: {}", path.string(), e.what());
        return nullptr;
    }
}

static std::string osu_title(const fs::path& chart, const std::string& language) {
    std::map<std::string, std::string> titles;
    if (platform_song_cache_use() != SongCacheUse::SCAN) {
        if (const auto cached = scores_manager.cached_song(chart.string())) {
            titles = {cached->titles.begin(), cached->titles.end()};
        }
    }
    if (titles.empty()) {
        titles = OsuParser(chart).metadata.title;
    }
    for (const std::string& wanted : {language, std::string("en")}) {
        if (std::string title = localized_text(titles, wanted, LocalizedTextFallback::ENGLISH_OR_FIRST);
            !title.empty()) {
            return title;
        }
    }
    return chart.parent_path().filename().string();
}

static std::vector<std::jthread> start_parse_threads(size_t songs, const std::function<void()>& work) {
    const unsigned workers = std::clamp(std::thread::hardware_concurrency(), 2u, 8u);
    std::vector<std::jthread> pool;
    for (unsigned t = 0; t < workers && t < songs; t++) {
        try {
            const OptionalThreads fewer_will_do;
            pool.emplace_back([&work] {
                const PlayerWaitsForThisThread hurry;
                work();
            });
        } catch (const std::system_error& e) {
            spdlog::warn("Song parsing with {} threads: {}", pool.size(), e.what());
            break;
        }
    }
    return pool;
}

static std::unordered_map<std::string, std::unique_ptr<SongParser>>
parse_songs_parallel(const std::vector<fs::path>& paths, std::stop_token stop) {
    std::vector<std::unique_ptr<SongParser>> parsed(paths.size());
    std::atomic<size_t> next{0};
    const std::function<void()> work = [&] {
        for (size_t i; (i = next.fetch_add(1)) < paths.size();) {
            if (stop.stop_requested()) {
                break;
            }
            parsed[i] = parse_song(paths[i]);
        }
    };
    std::vector<std::jthread> pool = start_parse_threads(paths.size(), work);
    if (pool.empty()) {
        work();
    }
    for (auto& th : pool) {
        th.join();
    }

    std::unordered_map<std::string, std::unique_ptr<SongParser>> out;
    for (size_t i = 0; i < paths.size(); i++) {
        if (parsed[i]) {
            out.emplace(paths[i].string(), std::move(parsed[i]));
        }
    }
    return out;
}

static SongParser take_parser(std::unordered_map<std::string, std::unique_ptr<SongParser>>& preparsed,
                              const fs::path& path) {
    auto it = preparsed.find(path.string());
    if (it != preparsed.end()) {
        SongParser p = std::move(*it->second);
        preparsed.erase(it);
        return p;
    }
    return SongParser(path);
}

struct FolderPlan {
    struct Entry {
        bool is_osu;
        size_t song;
        fs::path osu_folder;
    };
    std::vector<fs::path> songs;
    std::unordered_map<std::string, size_t> loose;
    std::unordered_map<std::string, std::vector<Entry>> folders;
    bool from_scan = false;

    void add_loose(const fs::path& chart) {
        loose.emplace(chart.string(), songs.size());
        songs.push_back(chart);
    }
    void add_song(std::vector<Entry>& folder, fs::path chart) {
        folder.push_back({false, songs.size(), {}});
        songs.push_back(std::move(chart));
    }
};

// Where the scan is trusted only the game itself changes song folders. The names stay in the listing's order, which the
// wheel depends on.
struct ListedName {
    fs::path::string_type name;
    bool is_directory;
};
static std::mutex kept_listings_mutex;
static std::map<std::string, std::shared_ptr<const std::vector<ListedName>>> kept_listings;
static std::set<std::string> folders_without_songs;

void forget_song_folders() {
    {
        std::scoped_lock lock(kept_listings_mutex);
        kept_listings.clear();
        folders_without_songs.clear();
    }
    navigation_scan::forget_new_folders();
}

static void keep_listing(const fs::path& path, std::vector<ListedName> names) {
    constexpr size_t MOST = 24;
    std::scoped_lock lock(kept_listings_mutex);
    if (kept_listings.size() >= MOST) {
        kept_listings.clear();
    }
    kept_listings[path.string()] = std::make_shared<const std::vector<ListedName>>(std::move(names));
}

// Adds what the plan has and the listing does not. Sorted, so that a download does not move a song.
static void add_planned_names(const FolderPlan& plan, std::vector<ListedName>& names) {
    std::map<fs::path::string_type, bool> all;
    for (ListedName& entry : names) {
        all.emplace(std::move(entry.name), entry.is_directory);
    }
    for (const auto& folder : plan.folders) {
        all.emplace(fs::path(folder.first).filename().native(), true);
    }
    for (const auto& chart : plan.loose) {
        all.emplace(fs::path(chart.first).filename().native(), false);
    }
    names.clear();
    for (const auto& [name, is_directory] : all) {
        names.push_back({name, is_directory});
    }
}

static std::shared_ptr<const std::vector<ListedName>> kept_listing(const fs::path& path, const FolderPlan& plan) {
    std::shared_ptr<const std::vector<ListedName>> names;
    {
        std::scoped_lock lock(kept_listings_mutex);
        const auto found = kept_listings.find(path.string());
        if (!plan.from_scan || found == kept_listings.end()) {
            return nullptr;
        }
        names = found->second;
    }
    size_t planned = 0;
    bool has_song_list = false;
    for (const ListedName& entry : *names) {
        const fs::path full = path / entry.name;
        planned += entry.is_directory ? plan.folders.count(full.string()) : plan.loose.count(full.string());
        has_song_list |= !entry.is_directory && is_song_list_file(full);
    }
    std::error_code ec;
    return planned == plan.folders.size() + plan.loose.size() && has_song_list == fs::exists(song_list_file(path), ec)
               ? names
               : nullptr;
}

class FolderSongs {
public:
    FolderSongs(const std::vector<fs::path>& paths, std::stop_token stop)
        : paths(paths), stop(std::move(stop)), parsed(paths.size()), taken(paths.size()), done(paths.size(), 0) {
        pool = start_parse_threads(paths.size(), work);
    }
    ~FolderSongs() {
        leaving = true;
        pool.clear();
    }
    FolderSongs(const FolderSongs&) = delete;
    FolderSongs& operator=(const FolderSongs&) = delete;

    SongParser take(size_t i) {
        if (!taken[i].test_and_set()) {
            prepare(i);
        } else {
            std::unique_lock lock(mutex);
            wake.wait(lock, [&] { return done[i] != 0; });
        }
        if (!parsed[i]) {
            return SongParser(paths[i]);
        }
        SongParser parser = std::move(*parsed[i]);
        parsed[i].reset();
        return parser;
    }

private:
    const std::vector<fs::path>& paths;
    const std::stop_token stop;
    std::vector<std::unique_ptr<SongParser>> parsed;
    std::vector<std::atomic_flag> taken;
    std::vector<char> done; // under mutex
    std::mutex mutex;
    std::condition_variable wake;
    std::atomic<size_t> next{0};
    std::atomic<bool> leaving{false};
    const std::function<void()> work = [this] {
        for (size_t i; !leaving && !stop.stop_requested() && (i = next.fetch_add(1)) < paths.size();) {
            if (!taken[i].test_and_set()) {
                prepare(i);
            }
        }
    };
    std::vector<std::jthread> pool; // last: ends before what it uses

    void prepare(size_t i) {
        parsed[i] = parse_song(paths[i]);
        {
            std::scoped_lock lock(mutex);
            done[i] = 1;
        }
        wake.notify_all();
    }
};

static std::unique_ptr<PreparedBack> make_back_box(const fs::path& path, const BoxDef* folder = nullptr) {
    BoxDef def{};
    def.genre_index = folder ? folder->genre_index : GenreIndex::NAMCO;
    return std::make_unique<PreparedBack>(path, def);
}

static void tell_about_new_songs() {
    static std::atomic<bool> told{false};
    if (const std::string_view hint = platform_traits().new_songs_hint; !hint.empty() && !told.exchange(true)) {
        notify(std::string(hint));
    }
}

static void apply_song_genre(PreparedSong* song, const BoxDef& box_def) {
    song->song_genre = box_def;
}

class NavigationLoad {
    std::shared_ptr<const SongIndex> index;
    const LoadRequest& request;
    std::function<void(PreparedEntry)> emit;
    std::atomic<bool> abort_loading{false};
    std::stop_token cancellation_token;
    std::stop_callback<std::function<void()>> cancellation;
    std::vector<fs::path> root_paths;
    std::string language;
    std::string player_1;
    std::string current_search;
    bool hide_dan;
    bool hide_collections;
    bool waiwai;
    bool waiwai_box;
    bool is_2p;
    bool ai_assigned;
    std::vector<fs::path> online_shared;
    bool reloading_roots;
    bool genre_box_defs_built = false;
    std::map<GenreIndex, BoxDef> genre_box_defs;
    BoxDef inline_back_def;
    std::optional<std::array<int, 3>> diff_sort_filter;
    navigation_scan::FolderScanner folder_scanner;
    std::unordered_map<std::string, BoxDef> box_def_cache;
    size_t boxes = 0;

    bool ensure_index() {
        if (abort_loading) {
            return false;
        }

        if (!index) {
            auto& library = get_song_library();

            if (!library.wait(abort_loading)) {
                if (abort_loading) {
                    return false;
                }

                throw std::runtime_error("Song indexing did not complete");
            }

            index = library.snapshot();
        }

        return true;
    }

    template<class Entry>
    void enqueue_box(std::unique_ptr<Entry> entry) {
        if constexpr (std::is_same_v<Entry, PreparedFolder>) {
            entry->directory_definition = parse_box_def(entry->path);

            try {
                entry->has_children = folder_scanner.has_child_folders(entry->path);
            } catch (const std::exception& e) {
                spdlog::warn("Folder scan of {} failed: {}", entry->path.string(), e.what());
            }
        }

        std::error_code ec;
        auto last_write = fs::last_write_time(entry->path, ec);
        entry->is_new = !ec && last_write >= fs::file_time_type::clock::now() - ch::weeks(2);
        emit(std::move(*entry));
        boxes++;
    }

    template<class Entry>
    void enqueue_inline_box(std::unique_ptr<Entry> entry) {
        if constexpr (std::is_same_v<Entry, PreparedFolder>) {
            entry->directory_definition = parse_box_def(entry->path);
        }

        emit(std::move(*entry));
    }

    void parse_song_list(const fs::path& path, const BoxDef& box_def, bool inline_mode);
    void load_current_directory_async(const fs::path& path);
    std::vector<fs::path> find_new_songs(const fs::path& path) const;
    // folders a collection draws songs from: its parent, or every root when it sits at one (the roots list as one)
    std::vector<fs::path> collection_scope(const fs::path& path) const {
        const fs::path parent = path.parent_path();
        return std::ranges::contains(root_paths, parent) ? root_paths : std::vector<fs::path>{parent};
    }
    // the folder beside the collection that holds song_path; empty if none or the collection itself
    fs::path collection_sibling(const fs::path& song_path, const fs::path& path) const {
        for (const fs::path& base : collection_scope(path)) {
            fs::path rel = song_path.lexically_relative(base);
            if (!rel.empty() && rel.begin()->string() != "..") {
                fs::path sibling = base / *rel.begin();
                return sibling == path ? fs::path{} : sibling;
            }
        }
        return {};
    }
    void load_collection_new(const fs::path& path, const BoxDef& box_def);
    void load_collection_difficulty(const fs::path& path, const BoxDef& box_def, int course, int level, int order = 1);
    void load_from_song_list(const fs::path& path, const fs::path& list_folder, const BoxDef& box_def,
                             bool mark_favorite, const std::optional<std::set<fs::path>>& scope = std::nullopt,
                             int max_songs = INT_MAX);
    std::unique_ptr<PreparedSong> make_collection_song(const fs::path& song_path, const BoxDef& box_def);
    fs::path resolve_song_entry(const SongListEntry& entry) const { return ::resolve_song_entry(*index, entry); }
    std::optional<std::set<fs::path>> surrounding_songs(const fs::path& path) {
        return ::surrounding_songs(path, root_paths, *index, folder_scanner, abort_loading);
    }
    void load_collection_recommended(const fs::path& path, const BoxDef& box_def);
    void load_collection_ai_assigned(const fs::path& path, const BoxDef& box_def);
    void load_collection_online_shared(const fs::path& path, const BoxDef& box_def);
    void load_collection_search(const fs::path& path, const BoxDef& box_def);
    void load_collection_play_count(const fs::path& path, const BoxDef& box_def);
    void scan_song_tree(const fs::path& path, FolderPlan& plan);
    void list_charts(std::vector<std::pair<fs::path, std::string>> work, FolderPlan& plan);
    void load_songs_inline_async(const fs::path& path, const BoxDef& box_def);
    BoxDef parse_box_def(const fs::path& path);

    bool is_song_file(const fs::path& path) { return is_library_song_file(path); }
    const BoxDef* box_def_for_genre(GenreIndex genre);
    bool only_gen4_songs();
    void load_gen4_genres(const fs::path& data_root);
    bool load_gen4_genre_songs(const fs::path& genre_path, const BoxDef& box_def);
    bool is_gen3_song_folder(const fs::path& path);
    void load_gen3_genres(const fs::path& data_root);
    bool load_gen3_genre_songs(const fs::path& genre_path, const BoxDef& box_def);
    bool is_gen4_song_folder(const fs::path& path);

public:
    NavigationLoad(const LoadRequest& request, const std::stop_token& stop, std::function<void(PreparedEntry)> emit)
        : index(request.index), request(request), emit(std::move(emit)), cancellation_token(stop),
          cancellation(stop, [this] { abort_loading = true; }), root_paths(request.roots), language(request.language),
          player_1(request.player_1), current_search(request.search), hide_dan(request.hide_dan),
          hide_collections(request.hide_collections), waiwai(request.waiwai), waiwai_box(request.waiwai_box),
          is_2p(request.is_2p), ai_assigned(request.ai_assigned), online_shared(request.online_shared),
          reloading_roots(request.kind == LoadRequest::Kind::ROOTS), inline_back_def(request.back_def),
          diff_sort_filter(request.difficulty), folder_scanner(stop) {}

    void run() {
        if (request.kind == LoadRequest::Kind::SUMMARIES) {
            prepare_folder_summaries(request, cancellation_token, emit);
            return;
        }

        if (request.kind == LoadRequest::Kind::INLINE) {
            load_songs_inline_async(request.path, request.box_def);
        } else if (reloading_roots) {
            std::string failures;

            for (const auto& root : root_paths) {
                if (abort_loading) {
                    break;
                }

                try {
                    load_current_directory_async(root);
                } catch (const std::exception& e) {
                    failures += root.string() + ": " + e.what() + "\n";
                } catch (...) {
                    failures += root.string() + ": unknown loading error\n";
                }
            }

            if (!failures.empty() && !abort_loading) {
                throw std::runtime_error("Failed to load song roots:\n" + failures);
            }
        } else {
            load_current_directory_async(request.path);
        }

        if (ai_assigned && !abort_loading && (reloading_roots || std::ranges::contains(root_paths, request.path))) {
            add_mode_box("ai_assigned_folder", "00 AI Mission", AI_ASSIGNED_COLLECTION, "#e6be32", "#8c6a10");
        }
        if (!online_shared.empty() && !abort_loading &&
            (reloading_roots || std::ranges::contains(root_paths, request.path))) {
            add_mode_box("online_shared_folder", "00 Shared Songs", ONLINE_SHARED_COLLECTION, "#ff6a3c", "#a8381a");
            add_mode_box("online_pass_folder", "00 Opponent Picks", ONLINE_PASS_COLLECTION, "#9a6cff", "#52309c");
        }
        if (is_2p && !abort_loading && (reloading_roots || std::ranges::contains(root_paths, request.path))) {
            if (waiwai) {
                add_mode_box("entry_game", "00 Waiwai Normal", WAIWAI_NORMAL_COLLECTION, "#3ca0ff", "#2366aa");
                add_mode_box("waiwai_tutorial_box", "00 Waiwai Tutorial", WAIWAI_TUTORIAL_COLLECTION, "#28b932",
                             "#106018");
            } else if (waiwai_box) {
                add_mode_box("entry_waiwai", "00 Waiwai Mode", WAIWAI_MODE_COLLECTION, "#3ca0ff", "#2366aa");
            }
        }
    }

private:
    void add_mode_box(const char* label, const char* path, const std::string& collection, const char* box_color,
                      const char* fore_color) {
        BoxDef def;
        def.name = font_manager.get_text_label(label);
        if (def.name.empty()) {
            return;
        }
        def.genre_index = GenreIndex::DEFAULT;
        def.collection = collection;
        def.box_color = {parse_hex_color(box_color)};
        def.fore_color = parse_hex_color(fore_color);
        PreparedFolder folder{fs::path(path), def};
        folder.tja_count = 0;
        folder.has_children = false;
        folder.directory_definition = def;
        emit(std::move(folder));
    }
};

fs::path resolve_song_entry(const SongIndex& index, const SongListEntry& entry) {
    fs::path final_path;
    // Hash is the primary reference. If several songs share it, title and
    // subtitle disambiguate only among candidates with that same hash.
    if (auto found = scores_manager.get_path_by_hash(entry.hash)) {
        final_path = *found;
    }
    if (!entry.title.empty() || !entry.subtitle.empty()) {
        auto by_title = index.find_exact_title(entry.title, entry.subtitle);
        if (!by_title) {
            by_title = index.find_song_by_title(entry.title, entry.subtitle);
        }
        if (by_title && scores_manager.get_single_hash(*by_title) == entry.hash) {
            final_path = *by_title;
        }
    }
    if (final_path.empty()) {
        if (auto song_path_opt = index.find_song_by_title(entry.title, entry.subtitle)) {
            final_path = *song_path_opt;
        }
    }
    return final_path;
}

std::string song_list_title(const TJAMetadata& metadata) {
    return !metadata.audio_tagged_title.empty()
               ? metadata.audio_tagged_title
               : localized_text(metadata.title, "en", LocalizedTextFallback::ENGLISH_OR_FIRST);
}

void NavigationLoad::parse_song_list(const fs::path& path, const BoxDef& box_def, bool inline_mode) {
    auto snapshot = read_song_list_snapshot(path);
    const auto& entries = snapshot.entries;
    std::vector<SongListEntry> out_entries;
    bool needs_rewrite = false;
    int songs_added = 0;

    // Resolve every entry first so the songs can be parsed in parallel
    std::vector<fs::path> resolved(entries.size());
    for (size_t i = 0; i < entries.size() && !abort_loading; i++) {
        resolved[i] = resolve_song_entry(entries[i]);
    }
    std::vector<fs::path> to_parse;
    for (const fs::path& p : resolved) {
        if (!p.empty()) {
            to_parse.push_back(p);
        }
    }
    auto preparsed = parse_songs_parallel(to_parse, cancellation_token);

    for (size_t i = 0; i < entries.size() && !abort_loading; i++) {
        const auto& entry = entries[i];
        const fs::path& final_path = resolved[i];
        if (final_path.empty()) {
            out_entries.push_back(entry);
            spdlog::warn("No song found for: {} | {}", entry.title, entry.subtitle);
            continue;
        }

        SongParser parser = take_parser(preparsed, final_path);
        const auto& subtitles = parser.metadata.subtitle;
        const std::string title = song_list_title(parser.metadata);
        const std::string subtitle = localized_text(subtitles, "en", LocalizedTextFallback::ENGLISH_OR_FIRST);
        const std::string correct_hash = scores_manager.get_single_hash(final_path);
        out_entries.push_back({correct_hash, title, subtitle});
        needs_rewrite |= entry.hash != correct_hash || entry.key() != out_entries.back().key();

        auto box = make_song_box(final_path, box_def, std::move(parser));
        box->preserve_order = true;
        if (box_def.collab) {
            fs::path genre_folder = navigation_scan::find_box_def_folder(final_path);
            if (!genre_folder.empty()) {
                if (BoxDef genre = parse_box_def(genre_folder); !genre.collab) {
                    apply_song_genre(box.get(), genre);
                }
            }
        }

        if (inline_mode && songs_added > 0 && songs_added % 10 == 0) {
            enqueue_inline_box(make_back_box(path.parent_path().parent_path(), &inline_back_def));
        }

        if (inline_mode) {
            enqueue_inline_box(std::move(box));
        } else {
            enqueue_box(std::move(box));
        }
        songs_added++;
    }

    if (needs_rewrite && !abort_loading) {
        normalize_song_list(path, std::move(snapshot), std::move(out_entries), cancellation_token);
    }
}

void NavigationLoad::load_current_directory_async(const fs::path& path) {
    BoxDef box_def = parse_box_def(path);

    inline_back_def = box_def;

#ifdef SUPPORT_FUMEN
    fs::path own_root = gen4::find_data_root(path);
    bool own_root_is_gen3 = false;
    if (own_root.empty() || !gen4::library_for(own_root)) {
        fs::path gen3_root = gen3::find_data_root(path);
        if (!gen3_root.empty() && gen3::library_for(gen3_root)) {
            own_root = gen3_root;
            own_root_is_gen3 = true;
        }
    }
    bool is_a_root = std::ranges::find(root_paths, path) != root_paths.end();
    if (!own_root.empty() && is_a_root && (own_root_is_gen3 || gen4::library_for(own_root))) {
        if (reloading_roots && !only_gen4_songs()) {
            BoxDef gen4_def = box_def;
            gen4_def.name = own_root.filename().string();
            gen4_def.genre_index = GenreIndex::DEFAULT;
            enqueue_box(std::make_unique<PreparedFolder>(own_root, gen4_def));

            return;
        }
        for (const fs::path& root : root_paths) {
            if (!gen4::find_data_root(root).empty()) {
                continue;
            }
            enqueue_box(make_back_box(root));
            break;
        }
        try {
            if (own_root_is_gen3) {
                load_gen3_genres(own_root);
            } else {
                load_gen4_genres(own_root);
            }
        } catch (const std::exception& e) {
            spdlog::error("Error listing arcade genres of {}: {}", own_root.string(), e.what());
            throw;
        }

        return;
    }
#endif

    if (navigation_scan::is_gen4_root(path) || navigation_scan::is_gen3_root(path)) {
        try {
            if (navigation_scan::is_gen3_root(path)) {
                load_gen3_genres(path);
            } else {
                load_gen4_genres(path);
            }
        } catch (const std::exception& e) {
            spdlog::error("Error listing gen4 genres of {}: {}", path.string(), e.what());
            throw;
        } catch (...) {
            spdlog::error("Unknown error listing gen4 genres of {}", path.string());
            throw;
        }

        return;
    }

    std::vector<fs::path> song_paths;
    try {
        for (const fs::directory_entry& entry : fs::directory_iterator(path)) {
            if (abort_loading) {
                break;
            }
            if (is_song_file(entry.path())) {
                song_paths.push_back(entry.path());
            }
        }
    } catch (const fs::filesystem_error&) { /* main loop reports errors */
    }
    auto preparsed = parse_songs_parallel(song_paths, cancellation_token);

    try {
        for (const fs::directory_entry& entry : fs::directory_iterator(path)) {
            if (abort_loading) {
                break;
            }
            const fs::path& curr_path = entry.path();
            try {
                if (!entry.is_directory()) {
                    if (is_song_list_file(curr_path)) {
                        if (!ensure_index()) {
                            break;
                        }

                        BoxDef entry_box_def = parse_box_def(curr_path);
                        parse_song_list(curr_path, entry_box_def, false);
                        continue;
                    }
                    if (is_song_file(curr_path)) {
                        enqueue_box(make_song_box(curr_path, box_def, take_parser(preparsed, curr_path)));
                    }
                    continue;
                }
                fs::path groot = navigation_scan::gen3_root_at(curr_path);
                if (navigation_scan::is_gen4_root(curr_path) || !groot.empty()) {
                    if (only_gen4_songs()) {
                        if (!groot.empty()) {
                            load_gen3_genres(groot);
                        } else {
                            load_gen4_genres(curr_path);
                        }
                        continue;
                    }
                    BoxDef gen4_def = box_def;
                    gen4_def.name = curr_path.filename().string();
#ifdef SUPPORT_FUMEN
                    if (!groot.empty()) {
                        if (const gen3::Library* lib = gen3::library_for(groot)) {
                            gen4_def.name = lib->game_name();
                        }
                    }
#endif
                    gen4_def.genre_index = GenreIndex::DEFAULT;
                    enqueue_box(std::make_unique<PreparedFolder>(groot.empty() ? curr_path : groot, gen4_def));
                    continue;
                }
                if (is_gen3_song_folder(curr_path)) {
                    enqueue_box(make_song_box(curr_path, box_def, SongParser(curr_path)));
                    continue;
                }
                if (is_gen4_song_folder(curr_path)) {
                    enqueue_box(make_song_box(curr_path, box_def, SongParser(curr_path)));
                    continue;
                }
                const size_t boxes_before = boxes;
                const bool has_definition = folder_scanner.has_def_file(curr_path);
                const auto new_folder = navigation_scan::looked_into(curr_path);
                if (has_definition || (new_folder && new_folder->is_pack)) {
                    BoxDef entry_box_def = parse_box_def(curr_path);
                    if (hide_dan && entry_box_def.genre_index == GenreIndex::DAN) {
                        continue;
                    }
                    if (hide_collections && !entry_box_def.collection.empty()) {
                        continue;
                    }
                    auto folder = std::make_unique<PreparedFolder>(curr_path, entry_box_def);
                    if (entry_box_def.collection == "RECOMMENDED") {
                        folder->tja_count = 10;
                    }
                    enqueue_box(std::move(folder));
                } else if (const fs::path chart = navigation_scan::first_osu_chart(curr_path); !chart.empty()) {
                    BoxDef osu_box_def = box_def;
                    osu_box_def.name = osu_title(chart, language);
                    std::unique_ptr<PreparedFolder> osu_folder =
                        std::make_unique<PreparedFolder>(curr_path, osu_box_def);
                    osu_folder->is_osu_folder = true;
                    enqueue_box(std::move(osu_folder));
                } else {
                    std::error_code ec;
                    auto it = fs::recursive_directory_iterator(curr_path, ec);
                    while (it != fs::end(it)) {
                        if (abort_loading) {
                            break;
                        }
                        try {
                            if (fs::is_directory(it->path()) && navigation_scan::is_osu_song_folder(it->path())) {
                                it.disable_recursion_pending();
                                BoxDef osu_box_def = box_def;
                                osu_box_def.name = it->path().filename().string();
                                enqueue_box(std::make_unique<PreparedFolder>(it->path(), osu_box_def));
                            } else if (is_song_file(it->path())) {
                                enqueue_box(make_song_box(it->path(), box_def, SongParser(it->path())));
                            }
                        } catch (const std::exception& inner) {
                            spdlog::warn("Skipping song: {}", inner.what());
                        }
                        it.increment(ec);
                        if (ec) {
                            ec.clear();
                        }
                    }
                }
                if (new_folder && boxes > boxes_before) {
                    tell_about_new_songs();
                }
            } catch (const std::exception& e) {
                spdlog::warn("Skipping entry: {}", e.what());
            }
        }
    } catch (const fs::filesystem_error& e) {
        spdlog::error("Error loading directory: {}", e.what());
        throw;
    } catch (const std::exception& e) {
        spdlog::error("Error loading directory {}: {}", path.string(), e.what());
        throw;
    } catch (...) {
        spdlog::error("Unknown error loading directory {}", path.string());
        throw;
    }
}

std::vector<fs::path> NavigationLoad::find_new_songs(const fs::path& path) const {
    std::vector<fs::path> hits;
    const auto two_weeks_ago = fs::file_time_type::clock::now() - ch::weeks(2);
    for (const fs::path& base : collection_scope(path)) {
        for (const auto& song_path : index->song_paths_under(base, &abort_loading)) {
            if (abort_loading) {
                return hits;
            }
            if (collection_sibling(song_path, path).empty()) {
                continue;
            }
            std::error_code ec;
            auto last_write = fs::last_write_time(song_path.parent_path(), ec);
            if (ec || last_write < two_weeks_ago) {
                continue;
            }
            hits.push_back(song_path);
        }
    }
    return hits;
}

void NavigationLoad::load_collection_new(const fs::path& path, const BoxDef& box_def) {
    std::vector<fs::path> hits;
    std::unordered_map<std::string, std::unique_ptr<SongParser>> preparsed;
    if (!ensure_index()) {
        return;
    }

    hits = find_new_songs(path);
    preparsed = parse_songs_parallel(hits, cancellation_token);

    const fs::path parent = path.parent_path();
    int songs_added = 0;
    for (const auto& h : hits) {
        if (abort_loading) {
            break;
        }
        if (songs_added > 0 && songs_added % 10 == 0) {
            enqueue_inline_box(make_back_box(parent, &inline_back_def));
        }
        auto song = make_song_box(h, box_def, take_parser(preparsed, h));
        apply_song_genre(song.get(), parse_box_def(collection_sibling(h, path)));
        song->fade_in(266);
        enqueue_inline_box(std::move(song));
        songs_added++;
    }
}

void NavigationLoad::load_collection_difficulty(const fs::path& path, const BoxDef& box_def, int course, int level,
                                                int order) {
    struct Hit {
        fs::path path;
        fs::path sibling;
        bool unmet;
    };
    std::vector<Hit> hits;

    const int crown_needed = (order == 2)   ? static_cast<int>(Crown::CLEAR)
                             : (order == 3) ? static_cast<int>(Crown::FC)
                             : (order == 4) ? static_cast<int>(Crown::DFC)
                                            : 0;

    if (!ensure_index()) {
        return;
    }

    const fs::path parent = path.parent_path();
    const auto scope = surrounding_songs(path);
    for (const auto& song_path : index->filter_difficulty(course, level, &abort_loading)) {
        if (abort_loading) {
            break;
        }

        fs::path sibling;
        if (scope) {
            if (!scope->contains(song_path)) {
                continue;
            }
            sibling = navigation_scan::find_box_def_folder(song_path);
        } else {
            // at a root: the song must sit below one of the collection folder's siblings
            sibling = collection_sibling(song_path, path);
            if (sibling.empty() || !fs::is_directory(sibling)) {
                continue;
            }
        }

        bool unmet = false;
        if (crown_needed > 0) {
            unmet = true;
            const auto& hashes = scores_manager.get_hashes(song_path);
            std::string hash = hashes[std::min(course, 4)];
            if (!hash.empty()) {
                auto score = scores_manager.get_score(hash, course, player_1);
                if (score.has_value() && static_cast<int>(score->crown) >= crown_needed) {
                    unmet = false;
                }
            }
        }
        hits.push_back(Hit{song_path, sibling, unmet});
    }

    if (crown_needed > 0) {
        std::ranges::stable_partition(hits, [](const Hit& h) { return h.unmet; });
    }

    std::vector<fs::path> hit_paths;
    hit_paths.reserve(hits.size());
    for (const auto& h : hits) {
        hit_paths.push_back(h.path);
    }
    auto preparsed = parse_songs_parallel(hit_paths, cancellation_token);

    int songs_added = 0;
    for (const auto& h : hits) {
        if (abort_loading) {
            break;
        }
        if (songs_added > 0 && songs_added % 10 == 0) {
            enqueue_inline_box(make_back_box(parent, &inline_back_def));
        }
        auto song = make_song_box(h.path, box_def, take_parser(preparsed, h.path));
        if (!h.sibling.empty()) {
            apply_song_genre(song.get(), parse_box_def(h.sibling));
        }
        song->sort_rank = h.unmet ? 0 : 1;
        song->fade_in(266);
        enqueue_inline_box(std::move(song));
        songs_added++;
    }
}

std::optional<std::set<fs::path>> surrounding_songs(const fs::path& path, const std::vector<fs::path>& roots,
                                                    const SongIndex& index, navigation_scan::FolderScanner& scanner,
                                                    const std::atomic<bool>& abort) {
    const fs::path parent = path.parent_path();
    if (std::ranges::contains(roots, parent)) {
        return std::nullopt;
    }

    std::set<fs::path> songs;
    std::error_code ec;
    fs::recursive_directory_iterator it(parent, fs::directory_options::skip_permission_denied, ec);
    const fs::recursive_directory_iterator end;
    for (; !ec && it != end && !abort; it.increment(ec)) {
        const fs::path& entry = it->path();
        std::error_code type_ec;
        if (it->is_directory(type_ec)) {
            if (scanner.has_def_file(entry) && !parse_navigation_box_def(entry, "").collection.empty()) {
                it.disable_recursion_pending();
            }
        } else if (is_song_list_file(entry)) {
            for (const auto& song_entry : read_song_list(entry)) {
                if (fs::path song_path = resolve_song_entry(index, song_entry); !song_path.empty()) {
                    songs.insert(std::move(song_path));
                }
            }
        } else if (entry.extension() == ".tja" || entry.extension() == ".osu") {
            songs.insert(entry);
        }
    }
    return songs;
}

std::unique_ptr<PreparedSong> NavigationLoad::make_collection_song(const fs::path& song_path, const BoxDef& box_def) {
    try {
        // The song cache answers for charts that were deleted since the last full scan, too.
        std::error_code ec;
        if (platform_song_cache_use() != SongCacheUse::SCAN && !online_songs::listed_version(song_path) &&
            !fs::exists(song_path, ec)) {
            spdlog::warn("Skipping song: {} is not there any more", song_path.string());
            return nullptr;
        }
        auto parser = parse_song(song_path);
        if (!parser) {
            return nullptr;
        }
        auto song = make_song_box(song_path, box_def, std::move(*parser));
        song->preserve_order = true;
        fs::path genre_folder = navigation_scan::find_box_def_folder(song_path);
        if (!genre_folder.empty()) {
            apply_song_genre(song.get(), parse_box_def(genre_folder));
        }
        song->fade_in(266);
        return song;
    } catch (const std::exception& e) {
        spdlog::warn("Skipping song: {}: {}", song_path.string(), e.what());
        return nullptr;
    }
}

void NavigationLoad::load_from_song_list(const fs::path& path, const fs::path& list_folder, const BoxDef& box_def,
                                         bool mark_favorite, const std::optional<std::set<fs::path>>& scope,
                                         int max_songs) {
    int songs_added = 0;
    for (const auto& entry : read_song_list(song_list_file(list_folder))) {
        if (abort_loading || songs_added >= max_songs) {
            break;
        }
        fs::path song_path;
        if (auto found = scores_manager.get_path_by_hash(entry.hash)) {
            song_path = *found;
        }
        if (!entry.title.empty() || !entry.subtitle.empty()) {
            auto by_title = index->find_exact_title(entry.title, entry.subtitle);
            if (by_title && (song_path.empty() || scores_manager.get_single_hash(*by_title) == entry.hash)) {
                song_path = *by_title;
            }
        }
        if (song_path.empty() || (scope && !scope->contains(song_path))) {
            continue;
        }
        auto song = make_collection_song(song_path, box_def);
        if (!song) {
            continue;
        }
        if (mark_favorite) {
            song->is_favorite = true;
        }
        if (songs_added > 0 && songs_added % 10 == 0) {
            enqueue_inline_box(make_back_box(path.parent_path(), &inline_back_def));
        }
        enqueue_inline_box(std::move(song));
        songs_added++;
    }
}

void NavigationLoad::load_collection_recommended(const fs::path& path, const BoxDef& box_def) {
    auto scope = surrounding_songs(path);
    auto all_songs =
        scope ? std::vector<fs::path>(scope->begin(), scope->end()) : index->songs_by_title(&abort_loading);

    std::mt19937 rng(std::random_device{}());
    std::shuffle(all_songs.begin(), all_songs.end(), rng);
    int songs_added = 0;
    for (const fs::path& song_path : all_songs) {
        if (abort_loading || songs_added >= 10) {
            break;
        }
        if (auto song = make_collection_song(song_path, box_def)) {
            enqueue_inline_box(std::move(song));
            songs_added++;
        }
    }
}

void NavigationLoad::load_collection_ai_assigned(const fs::path& path, const BoxDef& box_def) {
    if (!ensure_index()) {
        return;
    }
    auto charts = index->filter_difficulty(static_cast<int>(Difficulty::ONI), 10, &abort_loading);
    std::mt19937 rng(std::random_device{}());
    std::ranges::shuffle(charts, rng);
    int songs_added = 0;
    for (const fs::path& song_path : charts) {
        if (abort_loading || songs_added >= 10) {
            break;
        }
        if (auto song = make_collection_song(song_path, box_def)) {
            enqueue_inline_box(std::move(song));
            songs_added++;
        }
    }
}

void NavigationLoad::load_collection_online_shared(const fs::path& path, const BoxDef& box_def) {
    auto preparsed = parse_songs_parallel(online_shared, cancellation_token);
    const bool trusts_cache = platform_song_cache_use() == SongCacheUse::TRUST;
    std::unordered_map<std::string, std::optional<BoxDef>> genres;
    int songs_added = 0;
    for (const fs::path& song_path : online_shared) {
        if (abort_loading) {
            break;
        }
        if (songs_added > 0 && songs_added % 10 == 0) {
            enqueue_inline_box(make_back_box(path.parent_path(), &inline_back_def));
        }
        auto song = make_song_box(song_path, box_def, take_parser(preparsed, song_path));
        // One look for all songs of a genre folder: a look for each took 14 s for 600 on a slow card.
        const std::string genre_key =
            (trusts_cache ? song_path.parent_path().parent_path() : song_path.parent_path()).generic_string();
        auto genre = genres.find(genre_key);
        if (genre == genres.end()) {
            const fs::path genre_folder = navigation_scan::find_box_def_folder(song_path);
            genre = genres
                        .emplace(genre_key,
                                 genre_folder.empty() ? std::nullopt : std::optional(parse_box_def(genre_folder)))
                        .first;
        }
        if (genre->second) {
            apply_song_genre(song.get(), *genre->second);
        }
        song->fade_in(266);
        enqueue_inline_box(std::move(song));
        songs_added++;
    }
}

void NavigationLoad::load_collection_search(const fs::path& path, const BoxDef& box_def) {
    auto hits = index->search(current_search, &abort_loading);
    auto preparsed = parse_songs_parallel(hits, cancellation_token);

    int songs_added = 0;
    for (const fs::path& song_path : hits) {
        if (abort_loading) {
            break;
        }
        if (songs_added > 0 && songs_added % 10 == 0) {
            enqueue_inline_box(make_back_box(path.parent_path(), &inline_back_def));
        }
        auto song = make_song_box(song_path, box_def, take_parser(preparsed, song_path));
        fs::path genre_folder = navigation_scan::find_box_def_folder(song_path);
        if (!genre_folder.empty()) {
            apply_song_genre(song.get(), parse_box_def(genre_folder));
        }
        song->fade_in(266);
        enqueue_inline_box(std::move(song));
        songs_added++;
    }
}

void NavigationLoad::load_collection_play_count(const fs::path& path, const BoxDef& box_def) {
    std::unordered_map<fs::path, int> plays;
    for (const auto& [hash, count] : scores_manager.get_play_counts(player_1)) {
        if (auto song_path = scores_manager.get_path_by_diff_hash(hash)) {
            plays[*song_path] += count;
        }
    }
    std::vector<std::pair<fs::path, int>> hits(plays.begin(), plays.end());
    std::ranges::sort(hits, [](const auto& a, const auto& b) {
        return a.second != b.second ? a.second > b.second : a.first < b.first;
    });

    std::vector<fs::path> hit_paths;
    hit_paths.reserve(hits.size());
    for (const auto& h : hits) {
        hit_paths.push_back(h.first);
    }
    auto preparsed = parse_songs_parallel(hit_paths, cancellation_token);

    int songs_added = 0;
    for (const fs::path& song_path : hit_paths) {
        if (abort_loading) {
            break;
        }
        if (songs_added > 0 && songs_added % 10 == 0) {
            enqueue_inline_box(make_back_box(path.parent_path(), &inline_back_def));
        }
        auto song = make_song_box(song_path, box_def, take_parser(preparsed, song_path));
        song->preserve_order = true;
        fs::path genre_folder = navigation_scan::find_box_def_folder(song_path);
        if (!genre_folder.empty()) {
            apply_song_genre(song.get(), parse_box_def(genre_folder));
        }
        song->fade_in(266);
        enqueue_inline_box(std::move(song));
        songs_added++;
    }
}

static bool plan_from_known_files(const fs::path& path, FolderPlan& plan) {
    auto known = get_scanned_song_entries(path);
    if (!known) {
        return false;
    }
    const auto& base = path.native();
    const auto separator = fs::path::preferred_separator;
    if (path.has_filename() && path == path.lexically_normal() &&
        std::ranges::none_of(*known, [](const fs::path& file) { return file.extension() == ".osu"; }) &&
        std::ranges::all_of(*known, [&](const fs::path& file) {
            return file.native().size() > base.size() + 1 && file.native().starts_with(base) &&
                   file.native()[base.size()] == separator;
        })) {
        for (fs::path& file : *known) {
            if (file.extension() != ".tja") {
                continue;
            }
            const size_t end = file.native().find(separator, base.size() + 1);
            if (end == fs::path::string_type::npos) {
                plan.add_loose(file);
            } else {
                plan.add_song(plan.folders[fs::path(file.native().substr(0, end)).string()], std::move(file));
            }
        }
        plan.from_scan = true;
        return true;
    }
    std::set<fs::path> osu_dirs;
    for (const fs::path& file : *known) {
        if (file.extension() == ".osu") {
            osu_dirs.insert(file.parent_path());
        }
    }
    std::set<fs::path> osu_planned;
    for (const fs::path& file : *known) {
        const auto ext = file.extension();
        if (ext != ".tja" && ext != ".osu") {
            continue;
        }
        const fs::path relative = file.lexically_relative(path);
        if (relative.empty() || *relative.begin() == "..") {
            return false;
        }
        if (std::distance(relative.begin(), relative.end()) == 1) {
            plan.add_loose(file);
            continue;
        }
        const std::string key = (path / *relative.begin()).string();
        auto& planned = plan.folders[key];
        // a folder with an .osu chart is one box and is not looked into further (as scan_dir does)
        fs::path osu_dir;
        for (fs::path dir = file.parent_path(); dir.has_relative_path() && dir != path; dir = dir.parent_path()) {
            if (osu_dirs.contains(dir)) {
                osu_dir = dir;
            }
            if (dir == dir.parent_path()) {
                break;
            }
        }
        if (!osu_dir.empty()) {
            if (osu_planned.insert(osu_dir).second) {
                planned.push_back({true, 0, osu_dir});
            }
            continue;
        }
        plan.add_song(planned, file);
    }
    plan.from_scan = true;
    return true;
}

void NavigationLoad::scan_song_tree(const fs::path& path, FolderPlan& plan) {
    if (platform_song_cache_use() != SongCacheUse::SCAN) {
        if (plan_from_known_files(path, plan)) {
            return;
        }
        spdlog::info("Folder {}: not in the last full scan, listing it", path.string());
    }
    plan = {};
    std::error_code ec;
    std::vector<std::pair<fs::path, std::string>> work; // (dir to list, top-level key)
    for (fs::directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec)) {
        if (abort_loading) {
            break;
        }
        const fs::directory_entry& e = *it;
        std::error_code tec;
        if (e.is_directory(tec)) {
            std::string key = e.path().string();
            plan.folders[key];
            work.emplace_back(e.path(), key);
        } else if (e.is_regular_file(tec)) {
            auto ext = e.path().extension();
            if (ext == ".tja" || ext == ".osu") {
                plan.add_loose(e.path());
            }
        }
    }
    list_charts(std::move(work), plan);
}

void NavigationLoad::list_charts(std::vector<std::pair<fs::path, std::string>> work, FolderPlan& plan) {
    std::error_code ec;
    auto scan_dir = [&](const fs::path& dir, const std::string& key) {
        std::vector<fs::path> here, subdirs;
        bool is_osu = false;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            if (abort_loading) {
                return;
            }
            const fs::directory_entry& e = *it;
            std::error_code tec;
            if (e.is_directory(tec)) {
                subdirs.push_back(e.path());
                continue;
            }
            if (!e.is_regular_file(tec)) {
                continue;
            }
            auto ext = e.path().extension();
            if (ext == ".osu") {
                is_osu = true;
            }
            if (ext == ".tja" || ext == ".osu") {
                here.push_back(e.path());
            }
        }
        ec.clear();
        if (is_osu) {
            plan.folders[key].push_back({true, 0, dir});
            return;
        } // one box per osu folder, no recursion
        for (const auto& f : here) {
            plan.add_song(plan.folders[key], f);
        }
        for (const auto& d : subdirs) {
            work.emplace_back(d, key);
        }
    };
    for (size_t i = 0; i < work.size() && !abort_loading; i++) {
        auto [dir, key] = work[i];
        scan_dir(dir, key);
    }
}

void NavigationLoad::load_songs_inline_async(const fs::path& path, const BoxDef& box_def) {
    if (load_gen4_genre_songs(path, box_def)) {
        return;
    }
    if (load_gen3_genre_songs(path, box_def)) {
        return;
    }

    if (request.requires_index && !ensure_index()) {
        return;
    }

    int songs_added = 0;

    if (box_def.collection == "RECOMMENDED") {
        try {
            load_collection_recommended(path, box_def);
        } catch (const std::exception& e) {
            spdlog::error("Error loading recommended collection {}: {}", path.string(), e.what());
            throw;
        }
        return;
    }

    if (box_def.collection == AI_ASSIGNED_COLLECTION) {
        load_collection_ai_assigned(path, box_def);
        return;
    }

    if (box_def.collection == ONLINE_SHARED_COLLECTION) {
        load_collection_online_shared(path, box_def);
        return;
    }

    if (box_def.collection == "FAVORITE") {
        try {
            load_from_song_list(path, path, box_def, true);
        } catch (const std::exception& e) {
            spdlog::error("Error loading favorite collection {}: {}", path.string(), e.what());
            throw;
        }
        return;
    }

    if (box_def.collection == "RECENT") {
        try {
            load_from_song_list(path, request.recent_folder.value_or(path), box_def, false, surrounding_songs(path),
                                10);
        } catch (const std::exception& e) {
            spdlog::error("Error loading recent collection {}: {}", path.string(), e.what());
            throw;
        }
        return;
    }

    if (box_def.collection == "DIFFICULTY") {
        if (diff_sort_filter) {
            try {
                load_collection_difficulty(path, box_def, (*diff_sort_filter)[0], (*diff_sort_filter)[1],
                                           (*diff_sort_filter)[2]);
            } catch (const std::exception& e) {
                spdlog::error("Error loading difficulty collection {}: {}", path.string(), e.what());
                throw;
            }
            diff_sort_filter.reset();
        }
        return;
    }

    if (box_def.collection == "NEW") {
        try {
            load_collection_new(path, box_def);
        } catch (const std::exception& e) {
            spdlog::error("Error loading new collection {}: {}", path.string(), e.what());
            throw;
        }
        return;
    }

    if (box_def.collection == "SEARCH") {
        try {
            load_collection_search(path, box_def);
        } catch (const std::exception& e) {
            spdlog::error("Error loading search collection {}: {}", path.string(), e.what());
            throw;
        }
        return;
    }

    if (box_def.collection == "PLAY_COUNT") {
        try {
            load_collection_play_count(path, box_def);
        } catch (const std::exception& e) {
            spdlog::error("Error loading play count collection {}: {}", path.string(), e.what());
            throw;
        }
        return;
    }

    FolderPlan plan;
    scan_song_tree(path, plan);
    FolderSongs songs(plan.songs, cancellation_token);

    const auto add_planned = [&](const FolderPlan& from, const std::vector<FolderPlan::Entry>& entries,
                                 const std::function<SongParser(size_t)>& take) {
        for (const FolderPlan::Entry& planned : entries) {
            if (abort_loading) {
                break;
            }
            try {
                if (planned.is_osu) {
                    BoxDef osu_box_def = box_def;
                    osu_box_def.name = planned.osu_folder.filename().string();
                    auto folder = std::make_unique<PreparedFolder>(planned.osu_folder, osu_box_def);
                    folder->fade_in(266);
                    enqueue_inline_box(std::move(folder));
                } else {
                    if (songs_added > 0 && songs_added % 10 == 0) {
                        enqueue_inline_box(make_back_box(path.parent_path(), &inline_back_def));
                    }
                    auto box = make_song_box(from.songs[planned.song], box_def, take(planned.song));
                    box->fade_in(266);
                    enqueue_inline_box(std::move(box));
                    songs_added++;
                }
            } catch (const std::exception& inner) {
                spdlog::warn("Skipping song: {}", inner.what());
            }
        }
    };

    const auto add_new_folder = [&](const fs::path& folder) {
        const std::string key = folder.string();
        {
            std::scoped_lock lock(kept_listings_mutex);
            if (folders_without_songs.contains(key)) {
                return;
            }
        }
        FolderPlan found;
        list_charts({{folder, key}}, found);
        if (abort_loading) {
            return;
        }
        const auto& entries = found.folders[key];
        if (entries.empty()) {
            std::scoped_lock lock(kept_listings_mutex);
            folders_without_songs.insert(key);
            return;
        }
        const int before = songs_added;
        add_planned(found, entries, [&](size_t song) { return SongParser(found.songs[song]); });
        spdlog::info("Folder {}: new since the last full scan, {} songs", key, songs_added - before);
        if (songs_added > before) {
            tell_about_new_songs();
        }
    };

    const auto add_entry = [&](const fs::path& curr_path, bool is_directory) {
        try {
            if (!is_directory) {
                if (is_song_list_file(curr_path)) {
                    parse_song_list(curr_path, box_def, true);
                    return;
                }
                if (is_song_file(curr_path)) {
                    const auto loose = plan.loose.find(curr_path.string());
                    enqueue_inline_box(
                        make_song_box(curr_path, box_def,
                                      loose != plan.loose.end() ? songs.take(loose->second) : SongParser(curr_path)));
                }
                return;
            }
            const auto pit = plan.folders.find(curr_path.string());
            if (pit != plan.folders.end()) {
                add_planned(plan, pit->second, [&](size_t song) { return songs.take(song); });
            } else if (plan.from_scan && is_unknown_song_folder(curr_path)) {
                add_new_folder(curr_path);
            } // else nothing to show in it
        } catch (const std::exception& e) {
            spdlog::warn("Skipping entry: {}, {}", e.what(), curr_path.string());
        }
    };

    // In the listing's order: songs of the same name keep it.
    if (const auto kept = kept_listing(path, plan)) {
        for (const ListedName& entry : *kept) {
            if (abort_loading) {
                break;
            }
            add_entry(path / entry.name, entry.is_directory);
        }
    } else {
        try {
            const bool mirrored = plan.from_scan && online_songs::is_mirrored(path.string());
            std::vector<ListedName> names;
            fs::directory_iterator it(path);
            for (const fs::directory_iterator end; it != end; ++it) {
                std::error_code tec;
                const bool is_directory = it->is_directory(tec);
                if (abort_loading) {
                    break;
                }
                if (plan.from_scan) {
                    names.push_back({it->path().filename().native(), is_directory});
                }
                if (!mirrored) {
                    add_entry(it->path(), is_directory);
                }
            }
            if (mirrored) {
                add_planned_names(plan, names);
                for (const ListedName& entry : names) {
                    if (abort_loading) {
                        break;
                    }
                    add_entry(path / entry.name, entry.is_directory);
                }
            }
            if (plan.from_scan && !abort_loading) {
                keep_listing(path, std::move(names));
            }
        } catch (const fs::filesystem_error& e) {
            spdlog::error("Error loading directory: {}", e.what());
            throw;
        }
    }
}

BoxDef NavigationLoad::parse_box_def(const fs::path& path) {
    return cached_navigation_box_def(box_def_cache, path, language);
}

BoxDef cached_navigation_box_def(std::unordered_map<std::string, BoxDef>& cache, const fs::path& path,
                                 const std::string& language) {
    const auto key = path.string();
    const auto cached = cache.find(key);

    if (cached != cache.end()) {
        return cached->second;
    }

    BoxDef definition = parse_navigation_box_def(path, language);
    cache.emplace(key, definition);
    return definition;
}

static std::vector<Color> as_stops(const std::optional<Color>& color) {
    return color ? std::vector<Color>{*color} : std::vector<Color>{};
}

static std::vector<Color> parse_color_stops(const std::string& value, const fs::path& folder) {
    std::vector<Color> stops;
    std::stringstream ss(value);
    std::string item;
    try {
        while (std::getline(ss, item, ',')) {
            item.erase(0, item.find_first_not_of(" \t"));
            item.erase(item.find_last_not_of(" \t") + 1);
            stops.push_back(parse_hex_color(item));
        }
        if (stops.empty()) {
            throw std::invalid_argument("Empty colour list");
        }
    } catch (const std::invalid_argument& e) {
        spdlog::warn("Ignoring a colour in {}: {}", (folder / "box.def").string(), e.what());
        stops.clear();
    }
    return stops;
}

BoxDef parse_navigation_box_def(const fs::path& path, const std::string& language) {
    std::ifstream boxDef(path / "box.def");
    std::string line;
    BoxDef result;
    result.name = path.filename().string();
    result.genre_index = GenreIndex::DEFAULT;
    result.collection = "";
    bool title_localized = false;
    std::array<bool, 3> explanation_localized = {false, false, false};

    while (std::getline(boxDef, line)) {
        if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF &&
            static_cast<unsigned char>(line[1]) == 0xBB && static_cast<unsigned char>(line[2]) == 0xBF) {
            line.erase(0, 3);
        }
        line = utf8_from_utf8_or_sjis(line); // box.def files from older simulators are Shift-JIS
        line.erase(0, line.find_first_not_of(" \t\r\n"));
        line.erase(line.find_last_not_of(" \t\r\n") + 1);
        auto get_value = [&](const std::string& prefix) -> std::string { return line.substr(prefix.size()); };

        if (line.starts_with("#GENRE:")) {
            std::string genre = get_value("#GENRE:");
            result.genre_index = get_genre_index(genre);
            result.genre_label = genre;
        } else if (line.starts_with("#TITLE:")) {
            if (!title_localized) {
                result.name = get_value("#TITLE:");
            }
        } else if (line.starts_with("#TITLE")) {
            const std::string& lang = language;
            std::string lang_upper = lang;
            std::ranges::transform(lang_upper, lang_upper.begin(), ::toupper);
            std::string lang_prefix = "#TITLE" + lang_upper + ":";
            if (line.starts_with(lang_prefix)) {
                result.name = get_value(lang_prefix);
                title_localized = true;
            }
        } else if (line.starts_with("#COLLECTION:")) {
            std::string value = get_value("#COLLECTION:");
            if (value == "RECOMMENDED") {
                result.texture_index = TEXTURE_RECOMMENDED;
            } else if (value == "FAVORITE") {
                result.texture_index = TEXTURE_FAVORITE;
            }
            if (value == "COLLAB") {
                result.collab = true;
            } else {
                result.collection = value;
                result.genre_index = get_genre_index(value);
            }
        } else if (line.starts_with("#BOXCOLOR:")) {
            if (auto stops = parse_color_stops(get_value("#BOXCOLOR:"), path); !stops.empty()) {
                result.texture_index = TEXTURE_FLAT;
                result.box_color = std::move(stops);
            }
        } else if (line.starts_with("#BACKCOLOR:")) {
            if (auto stops = parse_color_stops(get_value("#BACKCOLOR:"), path); !stops.empty()) {
                result.texture_index = TEXTURE_FLAT;
                result.back_color = std::move(stops);
            }
        } else if (line.starts_with("#FORECOLOR:")) {
            if (const auto stops = parse_color_stops(get_value("#FORECOLOR:"), path); !stops.empty()) {
                result.fore_color = stops.front();
            }
        } else if (line.starts_with("#BOXEXPLANATION")) {
            for (int n = 0; n < 3; n++) {
                std::string plain_prefix = "#BOXEXPLANATION" + std::to_string(n + 1) + ":";
                if (line.starts_with(plain_prefix) && !explanation_localized[n]) {
                    result.explanation[n] = get_value(plain_prefix);
                }
            }
            const std::string& lang = language;
            std::string lang_upper = lang;
            std::ranges::transform(lang_upper, lang_upper.begin(), ::toupper);
            for (int n = 0; n < 3; n++) {
                std::string lang_prefix = "#BOXEXPLANATION" + lang_upper + std::to_string(n + 1) + ":";
                if (line.starts_with(lang_prefix)) {
                    result.explanation[n] = get_value(lang_prefix);
                    explanation_localized[n] = true;
                }
            }
        }
    }
    return result;
}

const BoxDef* NavigationLoad::box_def_for_genre(GenreIndex genre) {
    if (!genre_box_defs_built) {
        genre_box_defs_built = true;
        for (const fs::path& root : root_paths) {
            std::error_code ec;
#ifdef SUPPORT_FUMEN
            if (!gen4::find_data_root(root).empty() || !gen3::find_data_root(root).empty()) {
                continue;
            }
#endif
            if (!fs::is_directory(root, ec)) {
                continue;
            }
            for (const auto& entry : fs::directory_iterator(root, ec)) {
                if (abort_loading) {
                    return nullptr;
                }
                if (!fs::is_directory(entry.path(), ec)) {
                    continue;
                }
                if (navigation_scan::is_gen4_root(entry.path()) ||
                    !navigation_scan::gen3_root_at(entry.path()).empty()) {
                    continue;
                }
                if (!folder_scanner.has_def_file(entry.path())) {
                    continue;
                }
                BoxDef def = parse_box_def(entry.path());
                genre_box_defs.emplace(def.genre_index, def);
            }
        }
    }
    auto it = genre_box_defs.find(genre);
    return it != genre_box_defs.end() ? &it->second : nullptr;
}

bool NavigationLoad::only_gen4_songs() {
#ifdef SUPPORT_FUMEN
    int games = 0;
    std::error_code ec;
    for (const fs::path& root : root_paths) {
        if (!gen4::find_data_root(root).empty() || !gen3::find_data_root(root).empty()) {
            games++;
            continue;
        }
        if (!fs::is_directory(root, ec)) {
            continue;
        }
        for (const auto& entry : fs::directory_iterator(root, ec)) {
            if (navigation_scan::is_gen4_root(entry.path()) || !navigation_scan::gen3_root_at(entry.path()).empty()) {
                games++;
                continue;
            }
            return false;
        }
    }
    return games == 1;
#else
    return false;
#endif
}

void NavigationLoad::load_gen4_genres(const fs::path& data_root) {
#ifdef SUPPORT_FUMEN
    const gen4::Library* library = gen4::library_for(data_root);
    if (!library) {
        return;
    }

    const std::string& lang = language;
    for (int genre_no : gen4::genres_present(*library)) {
        if (abort_loading) {
            break;
        }
        GenreIndex genre = static_cast<GenreIndex>(gen4::genre_index_for(genre_no));

        BoxDef def;
        if (const BoxDef* like = box_def_for_genre(genre)) {
            def = *like;
        } else {
            if (auto colors = DEFAULT_COLORS.find(genre); colors != DEFAULT_COLORS.end()) {
                def.back_color = as_stops(colors->second[0]);
                def.fore_color = colors->second[1];
            }
        }
        def.name = gen4::genre_name(genre_no, lang);
        def.genre_index = genre;
        auto folder = std::make_unique<PreparedFolder>(gen4::genre_path(data_root, genre_no), def);
        folder->tja_count = 0;
        for (const gen4::OrderEntry& listing : library->order()) {
            if (listing.genre_no == genre_no) {
                folder->tja_count++;
            }
        }
        enqueue_box(std::move(folder));
    }
#else
    (void)data_root;
#endif
}

bool NavigationLoad::load_gen4_genre_songs(const fs::path& path, const BoxDef& box_def) {
#ifdef SUPPORT_FUMEN
    int genre_no = gen4::genre_of_path(path);
    if (genre_no < 0) {
        return false;
    }

    fs::path data_root = gen4::find_data_root(path);
    const gen4::Library* library = gen4::library_for(data_root);
    if (!library) {
        return false;
    }

    GenreIndex genre = static_cast<GenreIndex>(gen4::genre_index_for(genre_no));

    BoxDef def = box_def;
    if (const BoxDef* like = box_def_for_genre(genre)) {
        def = *like;
    } else if (auto colors = DEFAULT_COLORS.find(genre); colors != DEFAULT_COLORS.end()) {
        def.back_color = as_stops(colors->second[0]);
        def.fore_color = colors->second[1];
    }
    def.name = box_def.name;
    def.genre_index = genre;

    int songs_added = 0;
    for (const gen4::OrderEntry& listing : library->order()) {
        if (abort_loading) {
            break;
        }
        if (listing.genre_no != genre_no) {
            continue;
        }
        fs::path song_folder = data_root / "fumen" / listing.id;
        std::error_code ec;
        if (!fs::is_directory(song_folder, ec)) {
            continue;
        }
        if (songs_added > 0 && songs_added % 10 == 0) {
            enqueue_inline_box(make_back_box(data_root, &inline_back_def));
        }
        auto box = make_song_box(song_folder, def, SongParser(song_folder));
        box->preserve_order = true;
        box->fade_in(266);
        enqueue_inline_box(std::move(box));
        songs_added++;
    }
    return true;
#else
    (void)path;
    (void)box_def;
    return false;
#endif
}

bool NavigationLoad::is_gen3_song_folder(const fs::path& path) {
#ifdef SUPPORT_FUMEN
    if (path.parent_path().filename() != "fumen") {
        return false;
    }
    const gen3::Library* library = gen3::library_for(path);
    return library && library->find(path.filename().string()) != nullptr;
#else
    (void)path;
    return false;
#endif
}

void NavigationLoad::load_gen3_genres(const fs::path& data_root) {
#ifdef SUPPORT_FUMEN
    const gen3::Library* library = gen3::library_for(data_root);
    if (!library) {
        return;
    }

    for (const std::string& genre_name : gen3::genres_present(*library)) {
        if (abort_loading) {
            break;
        }
        GenreIndex genre = static_cast<GenreIndex>(gen3::genre_index_for(genre_name));

        BoxDef def;
        if (const BoxDef* like = box_def_for_genre(genre)) {
            def = *like;
        } else {
            if (auto colors = DEFAULT_COLORS.find(genre); colors != DEFAULT_COLORS.end()) {
                def.back_color = as_stops(colors->second[0]);
                def.fore_color = colors->second[1];
            }
        }
        def.name = genre_name;
        def.genre_index = genre;
        auto folder = std::make_unique<PreparedFolder>(gen3::genre_path(data_root, genre_name), def);
        folder->tja_count = 0;
        for (const gen3::SongEntry& e : library->songs()) {
            if (e.genre == genre_name) {
                folder->tja_count++;
            }
        }
        enqueue_box(std::move(folder));
    }
#else
    (void)data_root;
#endif
}

bool NavigationLoad::load_gen3_genre_songs(const fs::path& path, const BoxDef& box_def) {
#ifdef SUPPORT_FUMEN
    std::string genre_name = gen3::genre_of_path(path);
    if (genre_name.empty()) {
        return false;
    }

    fs::path data_root = gen3::find_data_root(path);
    const gen3::Library* library = gen3::library_for(data_root);
    if (!library) {
        return false;
    }

    GenreIndex genre = static_cast<GenreIndex>(gen3::genre_index_for(genre_name));

    BoxDef def = box_def;
    if (const BoxDef* like = box_def_for_genre(genre)) {
        def = *like;
    } else if (auto colors = DEFAULT_COLORS.find(genre); colors != DEFAULT_COLORS.end()) {
        def.back_color = as_stops(colors->second[0]);
        def.fore_color = colors->second[1];
    }
    def.name = box_def.name;
    def.genre_index = genre;

    int songs_added = 0;
    for (const gen3::SongEntry& listing : library->songs()) {
        if (abort_loading) {
            break;
        }
        if (listing.genre != genre_name) {
            continue;
        }
        fs::path song_folder = data_root / "fumen" / listing.id;
        std::error_code ec;
        if (!fs::is_directory(song_folder, ec)) {
            continue;
        }
        if (songs_added > 0 && songs_added % 10 == 0) {
            enqueue_inline_box(make_back_box(data_root, &inline_back_def));
        }
        auto box = make_song_box(song_folder, def, SongParser(song_folder));
        // The file's own order is the game's order.
        box->preserve_order = true;
        box->fade_in(266);
        enqueue_inline_box(std::move(box));
        songs_added++;
    }
    return true;
#else
    (void)path;
    (void)box_def;
    return false;
#endif
}

bool NavigationLoad::is_gen4_song_folder(const fs::path& path) {
#ifdef SUPPORT_FUMEN
    std::error_code ec;
    if (!fs::is_directory(path, ec)) {
        return false;
    }

    std::string id = path.filename().string();
    static const char* suffixes[] = {"_e", "_n", "_h", "_m", "_x"};
    bool has_chart = false;
    for (const char* suffix : suffixes) {
        if (fs::exists(path / (id + suffix + ".bin"), ec)) {
            has_chart = true;
            break;
        }
    }
    if (!has_chart) {
        return false;
    }

    return gen4::library_for(path) != nullptr;
#else
    (void)path;
    return false;
#endif
}

void prepare_navigation(const LoadRequest& request, const std::stop_token& stop,
                        const std::function<void(PreparedEntry)>& emit) {
    NavigationLoad(request, stop, emit).run();
}

PreparedSong::PreparedSong(const fs::path& path, BoxDef def, SongParser parser)
    : PreparedPresentation(path, std::move(def)), parser(std::move(parser)) {
    hashes = scores_manager.get_hashes(path);

#ifdef SUPPORT_FUMEN
    if (this->parser.is_fumen()) {
        return;
    }
#endif

    bool generated_hashes = false;

    for (const auto& [course, data] : this->parser.metadata.course_data) {
        if (course >= 0 && course < static_cast<int>(hashes.size()) && hashes[course].empty()) {
            hashes[course] = this->parser.get_diff_hash(course);
            generated_hashes |= !hashes[course].empty();
        }
    }

    if (generated_hashes) {
        scores_manager.add_path_binding(path, hashes);
    }
    this->parser.release_chart();
}

static void prepare_folder_summaries(const LoadRequest& request, const std::stop_token& stop,
                                     const std::function<void(PreparedEntry)>& emit) {
    for (const auto& path : request.summary_paths) {
        if (stop.stop_requested()) {
            return;
        }

        try {
            auto summary = scan_folder(path, request.player_1, request.player_2, stop);

            if (!stop.stop_requested()) {
                emit(PreparedFolderSummary{path, std::move(summary), request.score_revision});
            }
        } catch (const std::exception& e) {
            if (!stop.stop_requested()) {
                emit(PreparedFolderSummaryFailure{path, e.what(), request.score_revision});
            }
        } catch (...) {
            if (!stop.stop_requested()) {
                emit(PreparedFolderSummaryFailure{path, "Unknown folder scan error", request.score_revision});
            }
        }
    }
}
