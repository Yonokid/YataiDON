#include "navigator.h"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <limits>
#include <random>

#include "../../../libs/file/filesystem.h"
#include "../../../libs/gfx/text.h"
#include "../../../libs/network/network.h"
#include "../../../libs/notify.h"
#include "../../../libs/profiler.h"
#include "../../../libs/song_library_loader.h"
#include "../../../platform/platform.h"
#include "../song_select_script.h"
#include "box_back.h"
#include "box_song_osu.h"
#include "color_utils.h"
#include "navigation_scan.h"
#ifdef SUPPORT_FUMEN
#include "../../../libs/optional/gen3.h"
#include "../../../libs/optional/gen4.h"
#endif
#include <chrono>
#include <cmath>
#include <ranges>
#include <string_view>
#include <type_traits>
#include <utility>

static std::unique_ptr<SongBox> make_song_box(const fs::path& path, const BoxDef& box_def, SongParser parser,
                                              std::array<std::string, 5> hashes) {
    if (path.extension() == ".osu") {
        return std::make_unique<SongBoxOsu>(path, box_def, std::move(parser), std::move(hashes));
    }
    return std::make_unique<SongBox>(path, box_def, std::move(parser), std::move(hashes));
}

static std::unique_ptr<BackBox> make_back_box(const fs::path& parent_path, const BoxDef* folder = nullptr) {
    BoxDef d;
    d.back_color = {BackBox::COLOR};
    d.fore_color = BackBox::COLOR;
    d.genre_index = folder ? folder->genre_index : GenreIndex::NAMCO;
    return std::make_unique<BackBox>(parent_path, d);
}

static bool alpha_less(const std::string& a, const std::string& b) {
    size_t n = std::min(a.size(), b.size());
    for (size_t i = 0; i < n; i++) {
        unsigned char ca = std::tolower(static_cast<unsigned char>(a[i]));
        unsigned char cb = std::tolower(static_cast<unsigned char>(b[i]));
        if (ca != cb) {
            return ca < cb;
        }
    }
    return a.size() < b.size();
}

static void apply_song_genre(SongBox* song, const BoxDef& box_def) {
    song->song_genre_index = box_def.genre_index;
    song->song_genre_label = box_def.genre_label;
    if (box_def.box_color.empty() && box_def.back_color.empty() && !box_def.fore_color.has_value()) {
        return;
    }
    BoxColors colors = resolve_box_colors(box_def.box_color, box_def.back_color, box_def.fore_color);
    song->fore_color = colors.outline;
    song->text_color = colors.text;
}

static std::array<std::string, 2> song_list_keys(const TJAMetadata& metadata) {
    const std::string subtitle = "|" + localized_text(metadata.subtitle, "en", LocalizedTextFallback::ENGLISH_OR_FIRST);
    return {song_list_title(metadata) + subtitle,
            localized_text(metadata.title, "en", LocalizedTextFallback::ENGLISH_OR_FIRST) + subtitle};
}

namespace ch = std::chrono;

// These services must outlive navigation jobs during static destruction.
Navigator::Navigator() : song_library(get_song_library()) {
    init_song_list_writer();
    get_song_library_loader();
}

Navigator::~Navigator() {
    loader.shutdown();
}

void Navigator::emit_wheel_event(int id) {
    wheel_event = id;
    ++wheel_event_seq;
    if ((id == WHEEL_EVENT_OPEN_BEGIN || id == WHEEL_EVENT_OPEN_SWAP) && script) {
        script->start_folder_open();
    }

    if (id != WHEEL_EVENT_OPEN_BEGIN && id != WHEEL_EVENT_OPEN_SWAP && script) {
        script->finish_folder_open();
    }

    if (id == WHEEL_EVENT_OPEN_BEGIN || id == WHEEL_EVENT_CLOSE_BEGIN) {
        wheel_leg_ms = get_current_ms();
    }
}

bool Navigator::swap_is_early(int begin_id) const {
    if (!wheel_events_read || wheel_event != begin_id) {
        return false;
    }
    const double duration_scale =
        global_data.config->general.fast_transitions && begin_id == WHEEL_EVENT_OPEN_BEGIN ? 0.2 : 1.0;

    return (get_current_ms() - wheel_leg_ms) < kSwapDelayMs * duration_scale;
}

void Navigator::clear_directory_state(bool keep_genre_bg) {
    cancel_loading();
    is_inline = false;
    inline_state.reset();
    pending_inline_path.reset();
    pending_inline_folder = nullptr;
    if (!keep_genre_bg) {
        genre_bg.reset();
    }
    inline_streaming = false;
    items.clear();
    open_index = 0;
    folder_scanner.clear();
    box_def_cache.clear();
    is_processing = true;
    loading_complete = false;
}

void Navigator::load_all_roots() {
    clear_directory_state();
    reloading_roots = true;

    current_path = root_paths.empty() ? fs::path{} : root_paths.back();
    submit_load(make_load_request(LoadRequest::Kind::ROOTS));
}

// Empty when unset or not a box folder inside a song root: the back boxes walk parent paths up to
// an exact root, so the result has to be built on the root's own spelling.
fs::path Navigator::resolve_start_path() {
    if (start_path.empty()) {
        return {};
    }
    for (const fs::path& root : root_paths) {
        fs::path rel = (root / start_path).lexically_normal().lexically_relative(root.lexically_normal());
        if (rel.filename().empty()) {
            rel = rel.parent_path();
        }
        if (rel.empty() || rel == "." || *rel.begin() == "..") {
            continue;
        }
        std::error_code ec;
        if (fs::is_directory(root / rel, ec) && folder_scanner.has_def_file(root / rel)) {
            return root / rel;
        }
    }
    spdlog::warn("start_path {} is not a box folder inside tja_path, opening at the root", start_path.string());
    return {};
}

void Navigator::load_start_folder() {
    const fs::path start = resolve_start_path();
    const bool leaf = !start.empty() && !folder_scanner.has_child_folders(start);
    const fs::path target = leaf ? start.parent_path() : start;
    start_folder = leaf ? fs::path{} : start;
    // A folder without subfolders only opens inline, from its box in the parent listing.
    if (leaf) {
        restore_cursor_path = start;
        open_start_folder = start;
    }
    if (target.empty() || std::ranges::contains(root_paths, target)) {
        load_all_roots();
        return;
    }
    clear_directory_state();
    load_current_directory(target);
}

void Navigator::release_text() {
    for (auto& box : items) {
        box->unload_text();
        if (auto* folder = dynamic_cast<FolderBox*>(box.get())) {
            folder->release_files();
        }
    }
    if (inline_state && inline_state->saved_folder_box) {
        inline_state->saved_folder_box->unload_text();
        inline_state->saved_folder_box->release_files();
    }
    forget_prepared();
}

void Navigator::reset_for_skin_reload() {
    cancel_loading();
    inline_state.reset();
    pending_inline_folder = nullptr;
    pending_inline_path.reset();
    genre_bg.reset();
    items.clear();
    forget_prepared();

    script = nullptr;
    is_inline = false;
    inline_streaming = false;
    wheel_events_read = false;
    is_init = false;
}

void Navigator::reset_library() {
    reset_for_skin_reload();
    reopen_folder_path.reset();
    reopen_song_path.reset();
    restore_cursor_path.reset();
    open_start_folder.reset();
    recent_folder_path.reset();
    favorite_folder_path.reset();
    folder_scanner.clear();
    box_def_cache.clear();
    forget_song_folders();
    invalidate_folder_summaries();
    get_song_library_loader().stop();
    get_song_library().reset();
    is_preloaded = false;
}

void Navigator::preload(std::vector<fs::path> songs_paths) {
    if (is_preloaded) {
        return;
    }

    for (fs::path& root : songs_paths) {
        if (root.filename().empty()) {
            root = root.parent_path();
        }
    }

    root_paths = songs_paths;
    open_index = 0;

    get_song_library_loader().start(songs_paths);

    for (const fs::path& root_path : songs_paths) {
        std::error_code ec;
        for (fs::directory_iterator it(root_path, ec), end; !ec && it != end; it.increment(ec)) {
            const auto& entry = *it;
            if (!fs::is_directory(entry) || !folder_scanner.has_def_file(entry.path())) {
                continue;
            }
            BoxDef bd = parse_box_def(entry.path());
            if (bd.collection == "RECENT" && !recent_folder_path) {
                recent_folder_path = entry.path();
            }
            if (bd.collection == "FAVORITE" && !favorite_folder_path) {
                favorite_folder_path = entry.path();
            }
        }
        if (ec) {
            spdlog::warn("Cannot list song folder {}: {}", root_path.string(), ec.message());
        }
    }
    set_song_list_folders(favorite_folder_path.value_or(fs::path()), recent_folder_path.value_or(fs::path()));
    reload_favorites();
    is_preloaded = true;
}

static bool is_entry_of(const SongListEntry& entry, const std::string& hash, const std::array<std::string, 2>& keys) {
    if (entry.title.empty() && entry.subtitle.empty()) {
        return entry.hash == hash;
    }
    return std::ranges::contains(keys, entry.key());
}

void Navigator::remember_favorite(const SongListEntry& entry) {
    if (entry.title.empty() && entry.subtitle.empty()) {
        favorite_hashes.insert(entry.hash);
    } else {
        favorite_songs.insert(entry.key());
    }
}

bool Navigator::is_favorite_song(const SongBox& song) const {
    const auto keys = song_list_keys(song.parser.metadata);
    return favorite_songs.contains(keys[0]) || favorite_songs.contains(keys[1]) ||
           (!favorite_hashes.empty() &&
            favorite_hashes.contains(scores_manager.get_single_hash(song.parser.file_path)));
}

void Navigator::reload_favorites() {
    favorite_songs.clear();
    favorite_hashes.clear();
    if (!favorite_folder_path) {
        return;
    }
    for (const auto& e : read_song_list(song_list_file(*favorite_folder_path))) {
        remember_favorite(e);
    }
}

void Navigator::init(std::vector<fs::path> songs_paths) {
    t_background = tex.get_texture("box/background");
    emit_wheel_event(WHEEL_EVENT_SCENE_ENTRY);
    if (is_init &&
        (hide_dan != built_hide_dan || hide_collections != built_hide_collections || waiwai != built_waiwai ||
         is_2p != built_is_2p || ai_assigned != built_ai_assigned || online_shared != built_online_shared)) {
        cancel_loading();
        is_inline = false;
        inline_state.reset();
        pending_inline_path.reset();
        pending_inline_folder = nullptr;
        genre_bg.reset();
        awaiting_diff_sort = false;
        diff_sort_filter.reset();
        reopen_folder_path.reset();
        reopen_song_path.reset();
        items.clear();
        open_index = 0;
        is_init = false;
    }
    built_hide_dan = hide_dan;
    built_hide_collections = hide_collections;
    built_waiwai = waiwai;
    built_ai_assigned = ai_assigned;
    built_online_shared = online_shared;
    built_is_2p = is_2p;

    if (!is_init) {
        if (!is_preloaded) {
            preload(std::move(songs_paths));
        }
        load_start_folder();
        is_init = true;
    } else if (!resume_directory_load()) {
        if (global_data.config->limits.song_limit > 0) {
            cancel_loading();
            is_inline = false;
            inline_state.reset();
            pending_inline_path.reset();
            pending_inline_folder = nullptr;
            genre_bg.reset();
            awaiting_diff_sort = false;
            diff_sort_filter.reset();
            load_start_folder();
        } else {
            if (inline_state.has_value()) {
                if (open_index >= 0 && open_index < std::ssize(items) &&
                    dynamic_cast<SongBox*>(items[open_index].get())) {
                    reopen_song_path = items[open_index]->path;
                }

                reopen_folder_path = inline_state->saved_folder_box
                                         ? std::optional<fs::path>(inline_state->saved_folder_box->path)
                                         : std::nullopt;
                if (!reopen_folder_path) {
                    reopen_song_path.reset();
                }
                collapse_inline_now();
            }
            for (auto& item : items) {
                item->reset();
                item->fade_in(0);
            }
            if (pending_inline_folder != nullptr) {
                pending_inline_folder->reset();
                pending_inline_folder->expand_box();
            }
            set_positions(false, 0);
            if (!items.empty()) {
                get_current_item()->expand_box();
            }
        }
    }
    reload_favorites();
    for (auto& item : items) {
        if (auto* song = dynamic_cast<SongBox*>(item.get())) {
            song->is_favorite = is_favorite_song(*song);
        }
    }
    vertical_gallery = tex.options.contains(SCO::HORIZONTAL_SONG_SELECT) && tex.options.at(SCO::HORIZONTAL_SONG_SELECT);
    background_move = tex.require_animation<MoveAnimation>(0);
    background_fade_change = tex.require_animation<FadeAnimation>(5);
    bg_genre_index = items.empty() ? GenreIndex::TUTORIAL : items[open_index]->genre_index;
    last_bg_genre_index = bg_genre_index;
    bg_genre_pending = true;
    if (genre_bg.has_value()) {
        genre_bg->fade_in();
    }
}

void Navigator::collapse_inline_now() {
    if (!inline_state.has_value()) {
        return;
    }

    cancel_loading();

    InlineState& state = *inline_state;
    int end = state.first_song_index + state.songs_count;

    if (state.folder_index < 0 || state.folder_index >= std::ssize(items)) {
        return;
    }

    if (state.saved_folder_box) {
        if (state.first_song_index < 0 || end > std::ssize(items)) {
            return;
        }

        items.erase(items.begin() + state.first_song_index, items.begin() + end);
        items.erase(items.begin() + state.folder_index);
        items.insert(items.begin() + state.folder_index, std::move(state.saved_folder_box));
    }

    open_index = state.folder_index;
    items[open_index]->exit_box();

    inline_state.reset();
    pending_inline_folder = nullptr;
    pending_inline_path.reset();
    genre_bg.reset();
    is_inline = false;
    is_processing = false;
    inline_streaming = false;
    loading_complete = false;
}

void Navigator::cancel_loading() {
    loader.cancel();
    ++request_id;
    load_results.reset(request_id);
    loading_complete = false;
    summary_loading = false;
    active_summary_paths.clear();

    if (active_directory_load) {
        interrupted_directory_load = std::move(active_directory_load);
        active_directory_load.reset();
    }

    is_processing = false;
    inline_streaming = false;
    reloading_roots = false;
}

bool Navigator::resume_directory_load() {
    if (!interrupted_directory_load) {
        return false;
    }

    auto [kind, path] = std::move(*interrupted_directory_load);
    interrupted_directory_load.reset();

    if (global_data.config->limits.song_limit > 0) {
        load_start_folder();
    } else if (kind == LoadRequest::Kind::ROOTS) {
        load_all_roots();
    } else {
        open_index = 0;
        is_processing = true;
        request_directory(path);
    }

    return true;
}

LoadRequest Navigator::make_load_request(LoadRequest::Kind kind, const fs::path& path) {
    LoadRequest request;
    request.id = ++request_id;
    request.kind = kind;
    request.path = path;
    request.roots = root_paths;
    request.index = song_library.snapshot();
    request.box_def = pending_inline_box_def;

    auto has_song_list = [](const fs::path& folder) {
        const fs::path file = song_list_file(folder);
        std::error_code ec;
        return fs::exists(file, ec) || !read_song_list(file).empty();
    };

    if (kind == LoadRequest::Kind::DIRECTORY || kind == LoadRequest::Kind::INLINE) {
        request.requires_index =
            has_song_list(path) || (kind == LoadRequest::Kind::INLINE && !request.box_def.collection.empty());
    }

    request.back_def = inline_back_def;
    request.language = global_data.config->general.language;
    request.player_1 = records_of(PlayerNum::P1);
    request.player_2 = records_of(PlayerNum::P2);
    request.score_revision = score_revision;
    request.search = current_search;
    request.hide_dan = hide_dan;
    request.hide_collections = hide_collections;
    request.waiwai = waiwai;
    request.waiwai_box = !tex.options[SCO::DISABLE_WAIWAI];
    request.is_2p = is_2p;
    request.ai_assigned = ai_assigned;
    if (kind != LoadRequest::Kind::SUMMARIES) {
        request.online_shared = online_shared;
    }
    request.difficulty = diff_sort_filter;
    request.recent_folder = recent_folder_path;
    return request;
}

void Navigator::submit_load(LoadRequest request) {
    if (request.kind == LoadRequest::Kind::ROOTS || request.kind == LoadRequest::Kind::DIRECTORY) {
        active_directory_load = {request.kind, request.path};
    }

    interrupted_directory_load.reset();
    load_results.reset(request_id);
    loading_complete = false;
    wheel_held_since = 0.0;
    summary_loading = request.kind == LoadRequest::Kind::SUMMARIES;
    active_summary_paths = request.summary_paths;
    active_summary_revision = request.score_revision;

    if (synchronous_load) {
        load_results.append(NavigationLoader::execute(request));
    } else {
        loader.submit(std::move(request));
    }
}

void Navigator::request_directory(const fs::path& path) {
    setup_back_box(path, true);

    if (navigation_scan::is_gen3_root(path) && path.filename() == "data" && path.parent_path().filename() == "USRDIR" &&
        !items.empty()) {
        if (auto* back = dynamic_cast<BackBox*>(items.front().get())) {
            back->path = path.parent_path().parent_path().parent_path();
        }
    }

    current_path = path;
    submit_load(make_load_request(LoadRequest::Kind::DIRECTORY, path));
}

void Navigator::request_inline(const fs::path& path, BoxDef box_def) {
    pending_inline_box_def = std::move(box_def);
    submit_load(make_load_request(LoadRequest::Kind::INLINE, path));
}

void Navigator::apply_entry(PreparedEntry prepared, bool inline_mode) {
    std::visit(
        [&](auto&& entry) {
            using Entry = std::remove_cvref_t<decltype(entry)>;

            if constexpr (std::is_same_v<Entry, PreparedFolderSummaryFailure>) {
                if (entry.score_revision == score_revision && failed_folder_summaries.insert(entry.path).second) {
                    spdlog::warn("Folder summary of {} failed: {}", entry.path.string(), entry.error);
                }

                return;
            } else if constexpr (std::is_same_v<Entry, PreparedFolderSummary>) {
                if (entry.score_revision != score_revision) {
                    return;
                }

                folder_summaries[entry.path] = entry.summary;

                auto apply = [&](FolderBox* folder) {
                    if (folder && folder->path == entry.path) {
                        folder->crown = entry.summary.crown;
                        folder->crown_p2 = entry.summary.crown_p2;
                        folder->tja_count = entry.summary.tja_count;
                    }
                };

                for (auto& item : items) {
                    apply(dynamic_cast<FolderBox*>(item.get()));
                }

                apply(pending_inline_folder);
                return;
            } else {
                std::unique_ptr<BaseBox> box;

                if constexpr (std::is_same_v<Entry, PreparedSong>) {
                    auto song =
                        make_song_box(entry.path, entry.box_def, std::move(entry.parser), std::move(entry.hashes));

                    if (entry.song_genre) {
                        apply_song_genre(song.get(), *entry.song_genre);
                    }

                    song->is_favorite = entry.is_favorite || is_favorite_song(*song);
                    box = std::move(song);
                } else if constexpr (std::is_same_v<Entry, PreparedBack>) {
                    box = make_back_box(entry.path, &entry.box_def);
                } else {
                    if (entry.directory_definition) {
                        box_def_cache[entry.path.string()] = std::move(*entry.directory_definition);
                    }

                    if (entry.has_children) {
                        folder_scanner.remember_child_folders(entry.path, *entry.has_children);
                    }

                    auto folder = std::make_unique<FolderBox>(entry.path, entry.box_def);
                    folder->is_osu_folder = entry.is_osu_folder;

                    if (auto cached = folder_summaries.find(entry.path); cached != folder_summaries.end()) {
                        folder->crown = cached->second.crown;
                        folder->crown_p2 = cached->second.crown_p2;
                        folder->tja_count = cached->second.tja_count;
                    }

                    if (entry.tja_count >= 0) {
                        folder->tja_count = entry.tja_count;
                    }

                    box = std::move(folder);
                }

                box->preserve_order = entry.preserve_order;
                box->sort_rank = entry.sort_rank;
                box->is_new = entry.is_new;

                if (entry.fade_delay) {
                    box->fade_in(*entry.fade_delay);
                }

                if (inline_mode && inline_state) {
                    int insert_pos = inline_state->first_song_index + inline_state->songs_count;
                    items.insert(items.begin() + insert_pos, std::move(box));
                    ++inline_state->songs_count;
                } else {
                    items.push_back(std::move(box));
                }
            }
        },
        std::move(prepared));
}

void sort_items(std::vector<std::unique_ptr<BaseBox>>& items, int first_index, int last_index) {
    if (first_index >= 0 && last_index > first_index && last_index < static_cast<int>(items.size())) {

        std::vector<int> back_box_positions;
        std::vector<std::pair<std::string, std::unique_ptr<BaseBox>>> sortable;

        for (int i = first_index; i <= last_index; i++) {
            if (items[i]->text_name == "BACK_BOX" || items[i]->preserve_order) {
                back_box_positions.push_back(i - first_index);
            } else {
                std::string name = strip_text_markup(items[i]->text_name);
                sortable.emplace_back(std::move(name), std::move(items[i]));
            }
        }

        std::ranges::sort(sortable, [](const auto& a, const auto& b) {
            if (a.second->sort_rank != b.second->sort_rank) {
                return a.second->sort_rank < b.second->sort_rank;
            }
            return alpha_less(a.first, b.first);
        });

        int sortable_idx = 0;
        for (int i = first_index; i <= last_index; i++) {
            int relative = i - first_index;
            if (std::ranges::contains(back_box_positions, relative)) {
                // BACK_BOX slot — item was never moved, nothing to do
            } else {
                items[i] = std::move(sortable[sortable_idx++].second);
            }
        }
    }
}

std::string Navigator::records_of(PlayerNum seat) const {
    if (is_2p) {
        return get_player_id(seat);
    }
    const auto& network = global_data.config->network;
    return seat == PlayerNum::P1 ? network.access_code_1 : network.access_code_2;
}

void Navigator::invalidate_folder_summaries() {
    if (summary_loading) {
        loader.cancel();
        load_results.reset(++request_id);
        summary_loading = false;
        active_summary_paths.clear();
    }

    ++score_revision;
    folder_summaries.clear();
    failed_folder_summaries.clear();
    summary_player_1 = records_of(PlayerNum::P1);
    summary_player_2 = records_of(PlayerNum::P2);

    for (auto& item : items) {
        if (auto* folder = dynamic_cast<FolderBox*>(item.get())) {
            folder->crown.clear();
            folder->crown_p2.clear();
        }
    }

    if (pending_inline_folder) {
        pending_inline_folder->crown.clear();
        pending_inline_folder->crown_p2.clear();
    }
}

void Navigator::request_folder_summaries() {
    if (remote || is_processing || inline_streaming || pending_inline_path || summary_loading || synchronous_load) {
        return;
    }

    auto request = make_load_request(LoadRequest::Kind::SUMMARIES);

    auto add = [&](FolderBox* folder) {
        if (folder && !folder->collection.starts_with("WAIWAI_") && folder->collection != AI_ASSIGNED_COLLECTION &&
            folder->collection != ONLINE_PASS_COLLECTION && folder->collection != ONLINE_SHARED_COLLECTION &&
            folder->collection != "RECOMMENDED" && !folder_summaries.contains(folder->path) &&
            !failed_folder_summaries.contains(folder->path)) {
            request.summary_paths.push_back(folder->path);
        }
    };

    for (auto& item : items) {
        add(dynamic_cast<FolderBox*>(item.get()));
    }

    add(pending_inline_folder);

    if (!request.summary_paths.empty()) {
        submit_load(std::move(request));
    } else {
        --request_id;
    }
}

void Navigator::refresh_scores() {
    invalidate_folder_summaries();
    SongBox* curr_item = dynamic_cast<SongBox*>(get_current_item());
    if (curr_item) {
        curr_item->refresh_scores();
    }
}

void Navigator::flush_pending_boxes() {
    const auto persisted_revision = song_list_write_revision();

    if (persisted_revision != song_list_revision) {
        song_list_revision = persisted_revision;
        invalidate_folder_summaries();
    }

    if (summary_player_1 != records_of(PlayerNum::P1) || summary_player_2 != records_of(PlayerNum::P2)) {
        invalidate_folder_summaries();
    }

    std::deque<LoadResult> results = loader.take_results();
    prepare_coming(results);
    load_results.append(std::move(results));

    if (pending_inline_path) {
        return;
    }

    constexpr double APPLY_MS = 4.0;
    const double started_ms = get_current_ms();
    size_t budget = synchronous_load ? std::numeric_limits<size_t>::max() : 16;
    std::optional<LoadResult> terminal;
    do {
        const double left_ms =
            synchronous_load ? std::numeric_limits<double>::infinity() : APPLY_MS - (get_current_ms() - started_ms);
        terminal = load_results.apply(budget, left_ms, score_revision, [&](PreparedEntry entry) {
            try {
                apply_entry(std::move(entry), inline_state.has_value());
            } catch (const std::exception& e) {
                spdlog::warn("Skipping prepared entry: {}", e.what());
            }
        });
    } while (!terminal && !load_results.empty() && get_current_ms() - started_ms < APPLY_MS);

    if (terminal) {
        if (terminal->status == LoadResult::Status::FAILED) {
            spdlog::error("Navigation loading failed: {}", terminal->error);
        }

        if (summary_loading) {
            if (terminal->status == LoadResult::Status::FAILED && active_summary_revision == score_revision) {
                for (const auto& path : active_summary_paths) {
                    if (!folder_summaries.contains(path)) {
                        failed_folder_summaries.insert(path);
                    }
                }
            }

            active_summary_paths.clear();
            summary_loading = false;
        } else {
            loading_complete = true;
            reloading_roots = false;
            active_directory_load.reset();
        }
    }

    if (inline_state) {
        genre_bg_start = std::max(0, inline_state->first_song_index - 1);
        genre_bg_end = inline_state->first_song_index + inline_state->songs_count - 1;
    }

    if (loading_complete && inline_state.has_value() && swap_is_early(WHEEL_EVENT_OPEN_BEGIN)) {
        return;
    }

    if (loading_complete) {
        if (open_index >= items.size()) {
            open_index = 0;
        }
        if (inline_state.has_value()) {
            sort_items(items, genre_bg_start, genre_bg_end);
        } else if (items.size() > 1 && wheel_held_since == 0.0) {
            std::vector<int> sortable_indices;
            std::vector<std::unique_ptr<BaseBox>> sortable;
            int first_sortable = dynamic_cast<BackBox*>(items[0].get()) ? 1 : 0;
            for (int i = first_sortable; i < std::ssize(items); i++) {
                if (!items[i]->preserve_order) {
                    sortable_indices.push_back(i);
                    sortable.push_back(std::move(items[i]));
                }
            }
            std::ranges::sort(sortable, [](const std::unique_ptr<BaseBox>& a, const std::unique_ptr<BaseBox>& b) {
                return alpha_less(a->path.filename().string(), b->path.filename().string());
            });
            for (int j = 0; j < std::ssize(sortable_indices); j++) {
                items[sortable_indices[j]] = std::move(sortable[j]);
            }
        }
        if (restore_cursor_path && !inline_state.has_value()) {
            for (int i = 0; i < std::ssize(items); i++) {
                if (items[i]->path == *restore_cursor_path) {
                    open_index = i;
                    break;
                }
            }
            restore_cursor_path.reset();
        }

        if (inline_state.has_value() && reopen_song_path && reopen_folder_path) {
            const auto& folder = inline_state->saved_folder_box;
            if (folder && folder->path == *reopen_folder_path) {
                int first = inline_state->first_song_index;
                int end = std::min(first + inline_state->songs_count, static_cast<int>(items.size()));
                for (int i = first; i < end; i++) {
                    if (items[i]->path == *reopen_song_path) {
                        open_index = i;
                        break;
                    }
                }
            }
            reopen_folder_path.reset();
            reopen_song_path.reset();
        }

        if (hold_wheel()) {
            return;
        }
        hold_folder_files();
        set_positions(false, 800);
        if (!items.empty()) {
            items[open_index]->expand_box();
        }
        is_processing = false;
        if (inline_streaming && inline_state.has_value()) {
            emit_wheel_event(WHEEL_EVENT_OPEN_SWAP);
        }
        inline_streaming = false;
        loading_complete = false;
    }

    request_folder_summaries();
}

void Navigator::apply_diff_sort(int course, int level, int order) {
    last_diff_sort_result = {course, level};
    diff_sort_filter = std::array<int, 3>{course, level, order};
    awaiting_diff_sort = false;
    begin_inline_load();
}

void Navigator::cancel_diff_sort() {
    awaiting_diff_sort = false;
    diff_sort_filter.reset();
    inline_state.reset();
    pending_inline_path.reset();
    pending_inline_folder = nullptr;
}

static void push_song_list(const std::vector<SongListEntry>& entries, const char* kind) {
    const std::string account = song_list_account();
    if (account.empty()) {
        return;
    }
    std::vector<std::string> hashes;
    hashes.reserve(entries.size());
    for (const auto& entry : entries) {
        hashes.push_back(entry.hash);
    }
    network.update_song_list(account, kind, hashes);
}

void Navigator::toggle_favorite(SongBox* song) {
    if (!favorite_folder_path || hide_collections) {
        return;
    }
    invalidate_folder_summaries(); // song_list.txt counts change
    auto& s = song->parser.metadata.subtitle;
    std::string title = song_list_title(song->parser.metadata);
    std::string subtitle = localized_text(s, "en", LocalizedTextFallback::ENGLISH_OR_FIRST);
    const auto keys = song_list_keys(song->parser.metadata);

    fs::path song_list_path = song_list_file(*favorite_folder_path);
    auto entries = read_song_list(song_list_path);

    std::string hash = scores_manager.get_single_hash(song->parser.file_path);
    if (is_favorite_song(*song)) {
        favorite_songs.erase(keys[0]);
        favorite_songs.erase(keys[1]);
        favorite_hashes.erase(hash);
        std::erase_if(entries, [&](const SongListEntry& e) { return is_entry_of(e, hash, keys); });
        song->is_favorite = false;
        notify("Removed from favorites");
    } else {
        if (hash.empty()) {
            spdlog::warn("Cannot favorite song without a hash: {}", song->path.string());
            return;
        }

        entries.insert(entries.begin(), {std::move(hash), title, subtitle});
        remember_favorite(entries.front());
        song->is_favorite = true;
        notify("Added to favorites");
    }

    queue_song_list_write(song_list_path, entries);
    push_song_list(entries, "favorites");
}

void Navigator::add_to_recent(const SongBox* song) {
    if (!recent_folder_path || hide_collections) {
        return;
    }
    invalidate_folder_summaries(); // song_list.txt counts change
    fs::path song_list_path = song_list_file(*recent_folder_path);

    auto& subtitles = song->parser.metadata.subtitle;
    std::string title = song_list_title(song->parser.metadata);
    std::string subtitle = localized_text(subtitles, "en", LocalizedTextFallback::ENGLISH_OR_FIRST);
    std::string hash = scores_manager.get_single_hash(song->parser.file_path);

    if (hash.empty()) {
        spdlog::warn("Cannot record recent song without a hash: {}", song->path.string());
        return;
    }

    auto entries = read_song_list(song_list_path);
    const auto keys = song_list_keys(song->parser.metadata);
    std::erase_if(entries, [&](const SongListEntry& e) { return is_entry_of(e, hash, keys); });
    entries.insert(entries.begin(), {std::move(hash), title, subtitle});
    if (std::ssize(entries) > 25) {
        entries.resize(25);
    }

    queue_song_list_write(song_list_path, entries);
    push_song_list(entries, "recent");
    promote_recent_box(song);
}

void Navigator::promote_recent_box(const SongBox* song) {
    if (!inline_state.has_value() || pending_inline_folder == nullptr) {
        return;
    }
    if (pending_inline_folder->collection != "RECENT") {
        return;
    }

    int first = inline_state->first_song_index;
    int end = first + inline_state->songs_count;
    if (first < 0 || end > std::ssize(items)) {
        return;
    }

    std::vector<int> slots;
    for (int i = first; i < end; i++) {
        if (dynamic_cast<SongBox*>(items[i].get())) {
            slots.push_back(i);
        }
    }

    int pos = -1;
    for (int i = 0; i < std::ssize(slots); i++) {
        if (items[slots[i]]->path == song->path) {
            pos = i;
            break;
        }
    }
    if (pos <= 0) {
        return; // not in this listing, or already first
    }

    auto moved = std::move(items[slots[pos]]);
    for (int i = pos; i > 0; i--) {
        items[slots[i]] = std::move(items[slots[i - 1]]);
    }
    items[slots[0]] = std::move(moved);

    // Keep the cursor on the same song rather than on whatever slid into
    // its slot.
    if (open_index == slots[pos]) {
        open_index = slots[0];
    } else {
        for (int i = 0; i < pos; i++) {
            if (open_index == slots[i]) {
                open_index = slots[i + 1];
                break;
            }
        }
    }
}

BoxDef Navigator::parse_box_def(const fs::path& path) {
    return cached_navigation_box_def(box_def_cache, path, global_data.config->general.language);
}

BoxDef Navigator::parse_box_def_uncached(const fs::path& path) {
    return parse_navigation_box_def(path, global_data.config->general.language);
}

void Navigator::close_open_song() {
    if (open_index >= 0 && open_index < std::ssize(items) && dynamic_cast<SongBox*>(items[open_index].get())) {
        items[open_index]->close_box();
    }
}

void Navigator::exit_inline() {
    if (!inline_state) {
        return;
    }
    emit_wheel_event(WHEEL_EVENT_CLOSE_BEGIN);
    InlineState& state = *inline_state;

    // Kick off fade_out on all inserted items
    int end = state.first_song_index + state.songs_count;
    for (int i = std::max(0, state.first_song_index - 1); i < end; i++) {
        items[i]->fade_out(250);
    }

    state.fading_out = true;
    if (pending_inline_folder) {
        pending_inline_folder->exit_box();
    }
    if (genre_bg) {
        genre_bg->close_sides();
    }
    is_inline = false;
    is_processing = true;
}

void Navigator::begin_inline_load() {
    emit_wheel_event(WHEEL_EVENT_OPEN_BEGIN);
    inline_back_def = pending_inline_box_def;

    if (pending_inline_folder) {
        inline_back_def.genre_index = pending_inline_folder->genre_index;
    }

    submit_load(make_load_request(LoadRequest::Kind::INLINE, *pending_inline_path));
    diff_sort_filter.reset();
    bg_genre_pending = false;
    items[open_index]->enter_box();
    genre_bg_start = open_index;
    genre_bg_end = open_index;
    genre_bg.emplace(items[open_index]->text_name, items[open_index]->back_color, items[open_index]->texture_index);
    is_processing = true;
}

// NOLINTNEXTLINE(performance-unnecessary-value-param): setup_back_box can destroy the item owning the argument.
void Navigator::load_current_directory(const fs::path path) {
    close_open_song();
    BoxDef box_def = parse_box_def(path);
    const bool kept_root = platform_song_cache_use() != SongCacheUse::SCAN && std::ranges::contains(root_paths, path);
    bool has_children = kept_root || folder_scanner.has_child_folders(path);

#ifdef SUPPORT_FUMEN
    bool own_path_is_arcade_root = !gen4::find_data_root(path).empty() || !gen3::find_data_root(path).empty();
#else
    bool own_path_is_arcade_root = false;
#endif
    if (has_children && root_paths.size() > 1 && !reloading_roots && std::ranges::contains(root_paths, path) &&
        !own_path_is_arcade_root) {
        if (inline_state.has_value()) {
            collapse_inline_now();
            return;
        }

        {
            fs::path game;
#ifdef SUPPORT_FUMEN
            game = gen4::find_data_root(current_path);
            if (game.empty()) {
                game = gen3::find_data_root(current_path);
            }
#endif
            if (!game.empty()) {
                restore_cursor_path = game;
            } else if (open_index >= 0 && open_index < std::ssize(items)) {
                restore_cursor_path = items[open_index]->path;
            }
        }
        load_all_roots();
        return;
    }

    if (!has_children && !items.empty()) {
        if (inline_state.has_value()) {
            collapse_inline_now();
            items[open_index]->close_box();
            for (int i = 0; i < std::ssize(items); i++) {
                if (items[i]->path == path) {
                    open_index = i;
                    break;
                }
            }
            set_positions(true, 0);
        }

        InlineState state;
        state.folder_index = open_index;
        state.first_song_index = open_index + 1;
        state.songs_count = 0;
        pending_inline_folder = static_cast<FolderBox*>(items[open_index].get());
        inline_state = std::move(state);
        pending_inline_path = path;
        pending_inline_box_def = box_def;

        if (box_def.collection == "DIFFICULTY") {
            diff_sort_scope.reset();
            std::atomic<bool> no_cancel{false};
            if (song_library.wait(no_cancel)) {
                diff_sort_scope =
                    surrounding_songs(path, root_paths, *song_library.snapshot(), folder_scanner, no_cancel);
            }
            awaiting_diff_sort = true;
            return;
        }

        begin_inline_load();
        return;
    }

    if (is_inline) {
        exit_inline();
        return;
    }

    open_index = 0;
    folder_scanner.clear();
    box_def_cache.clear();
    if (platform_song_cache_use() != SongCacheUse::SCAN) {
        box_def_cache.emplace(path.string(), box_def);
    }
    setup_back_box(path, true);
    cancel_loading();
    is_processing = true;
    request_directory(path);
}

void Navigator::refresh() {
    if (is_processing) {
        return;
    }
    close_open_song();
    collapse_inline_now();
    forget_scanned_song_files();
    invalidate_folder_summaries();
    if (const BaseBox* box = get_current_item()) {
        restore_cursor_path = box->path;
    }

    const bool in_folder = !items.empty() && dynamic_cast<BackBox*>(items.front().get());
    if (!in_folder && (current_path.empty() || std::ranges::contains(root_paths, current_path))) {
        load_all_roots();
        return;
    }
    clear_directory_state();
    request_directory(current_path);
}

bool Navigator::close_folder() {
    if (is_inline) {
        exit_inline();
        return true;
    }
    if (!items.empty() && dynamic_cast<BackBox*>(items.front().get())) {
        load_current_directory(items.front()->path);
        return true;
    }
    return false;
}

void Navigator::show_remote(std::vector<std::unique_ptr<BaseBox>> boxes, int cursor, std::unique_ptr<FolderBox> folder,
                            int first, int count) {
    const bool already_open = folder && inline_state && !inline_state->fading_out && genre_bg;
    const bool popping_out = !folder && genre_bg && genre_bg->phase() == GenreBG::Phase::POP_OUT;
    close_open_song();
    clear_directory_state(popping_out);
    remote = true;
    items = std::move(boxes);
    open_index = items.empty() ? 0 : std::clamp(cursor, 0, static_cast<int>(items.size()) - 1);
    bg_genre_pending = true;
    if (folder && first >= 0 && count >= 0 && first + count <= std::ssize(items)) {
        genre_bg.emplace(folder->text_name, folder->back_color, folder->texture_index);
        if (already_open) {
            genre_bg->settle();
        } else {
            for (int i = first; i < first + count; i++) {
                items[i]->fade_in(450); // after the frame pops in, as the host's songs stream in
            }
        }
        InlineState state;
        state.folder_index = std::max(0, first - 1);
        state.first_song_index = first;
        state.songs_count = count;
        state.saved_folder_box = std::move(folder);
        inline_state = std::move(state);
        is_inline = true;
        genre_bg_start = std::max(0, first - 1);
        genre_bg_end = first + count - 1;
    }
    set_positions(true, 0);
    if (!items.empty()) {
        items[open_index]->expand_box();
    }
    is_processing = false;
}

void Navigator::end_remote() {
    if (!remote) {
        return;
    }
    close_open_song();
    clear_directory_state();
    is_processing = false;
    remote = false;
    is_init = false;
}

bool Navigator::jump_to_song(const std::string& hash) {
    auto song_path_opt = scores_manager.get_path_by_diff_hash(hash);
    if (!song_path_opt) {
        spdlog::warn("jump_to_song: no song found for hash {}", hash);
        return false;
    }
    return jump_to_song_path(*song_path_opt);
}

bool Navigator::jump_to_song_path(const fs::path& song_path) {
    struct SynchronousLoad {
        bool& flag;
        explicit SynchronousLoad(bool& flag) : flag(flag) { flag = true; }
        ~SynchronousLoad() { flag = false; }
    } synchronous(synchronous_load);

    std::vector<fs::path> chain;
    fs::path cur = song_path;
    while (true) {
        fs::path folder = navigation_scan::find_box_def_folder(cur);
        const bool is_root = std::ranges::contains(root_paths, folder);
        if (folder.empty() || (is_root && !chain.empty())) {
            break;
        }
        chain.push_back(folder);
        if (is_root || std::ranges::contains(root_paths, folder.parent_path())) {
            break;
        }
        cur = folder;
    }
    if (chain.empty()) {
        spdlog::warn("jump_to_song: could not resolve a genre folder for {}", song_path.string());
        return false;
    }
    std::ranges::reverse(chain);

    BoxDef final_box_def = parse_box_def(chain.back());
    if (!final_box_def.collection.empty()) {
        spdlog::warn("jump_to_song: song resolves into a synthetic collection folder, not supported: {}",
                     chain.back().string());
        return false;
    }

    close_open_song();
    cancel_loading();
    is_inline = false;
    inline_state.reset();
    pending_inline_path.reset();
    pending_inline_folder = nullptr;
    genre_bg.reset();
    awaiting_diff_sort = false;
    diff_sort_filter.reset();

    auto load_full = [&](const fs::path& folder) {
        open_index = 0;
        folder_scanner.clear();
        box_def_cache.clear();
        setup_back_box(folder, true);
        loading_complete = false;
        request_directory(folder);
        flush_pending_boxes();
    };

    const bool at_the_top = std::ranges::contains(root_paths, chain.front());
    if (at_the_top || (root_paths.size() > 1 && std::ranges::contains(root_paths, chain.front().parent_path()))) {
        load_all_roots();
        flush_pending_boxes();
    } else {
        load_full(chain.front().parent_path());
    }
    for (size_t i = 0; i + 1 < chain.size(); i++) {
        load_full(chain[i]);
    }

    fs::path final_folder = chain.back();
    bool final_has_children = folder_scanner.has_child_folders(final_folder);

    if (!at_the_top && (final_has_children || items.empty())) {
        load_full(final_folder);
    } else if (!at_the_top) {
        int folder_index = -1;
        for (int i = 0; i < std::ssize(items); i++) {
            if (items[i]->path == final_folder) {
                folder_index = i;
                break;
            }
        }
        if (folder_index < 0) {
            spdlog::warn("jump_to_song: could not locate folder box for {}", final_folder.string());
            return false;
        }

        items[open_index]->close_box();
        open_index = folder_index;
        set_positions(true, 0);
        items[open_index]->expand_box();
        items[open_index]->enter_box();

        FolderBox* folder_box = static_cast<FolderBox*>(items[open_index].get());
        for (auto& item : items) {
            if (item && item->position > folder_box->position) {
                item->move_box(tex.screen_width + 150, 600);
            }
        }

        InlineState state;
        state.folder_index = open_index;
        state.first_song_index = open_index + 1;
        state.songs_count = 0;
        state.saved_folder_box = std::unique_ptr<FolderBox>(static_cast<FolderBox*>(items[open_index].release()));
        pending_inline_folder = folder_box;
        inline_state = std::move(state);

        setup_back_box(final_folder, false, folder_box);
        genre_bg.emplace(folder_box->text_name, folder_box->back_color, folder_box->texture_index);
        genre_bg->settle();

        loading_complete = false;
        is_inline = true;
        request_inline(final_folder, final_box_def);
        flush_pending_boxes();
    }

    if (items.empty()) {
        spdlog::warn("jump_to_song: destination folder loaded no items for {}", song_path.string());
        return false;
    }

    int target_index = -1;
    for (int i = 0; i < std::ssize(items); i++) {
        if (items[i]->path == song_path) {
            target_index = i;
            break;
        }
    }
    if (target_index < 0) {
        spdlog::warn("jump_to_song: song loaded but not found among items: {}", song_path.string());
        return false;
    }

    items[open_index]->close_box();
    open_index = target_index;
    bg_genre_index = items[open_index]->genre_index;
    last_bg_genre_index = bg_genre_index;
    bg_genre_pending = false;
    set_positions(true, 0);
    items[open_index]->expand_box();
    background_fade_change->start();
    is_processing = false;
    return true;
}

bool Navigator::is_genre_folder(BaseBox* item) {
    return dynamic_cast<FolderBox*>(item) != nullptr && item->collection.empty() &&
           item->genre_index != GenreIndex::DAN && item->genre_index != GenreIndex::TUTORIAL;
}

bool Navigator::move_to_first_song() {
    if (items.empty() || inline_streaming || remote) {
        return false;
    }
    int first = 0;
    int end = static_cast<int>(std::ssize(items));
    if (const InlineState* folder = open_folder()) {
        first = folder->first_song_index;
        end = folder->first_song_index + folder->songs_count;
    }
    for (int i = std::max(first, 0); i < std::min<int>(end, std::ssize(items)); i++) {
        auto* song = dynamic_cast<SongBox*>(items[i].get());
        if (song != nullptr && !song->get_diffs().empty()) {
            if (i != open_index) {
                navigate(i - open_index, true);
            }
            return true;
        }
    }
    return false;
}

bool Navigator::move_to_random_song() {
    if (items.empty() || inline_streaming || remote) {
        return false;
    }
    static std::mt19937 rng(std::random_device{}());
    auto playable_in = [&](int first, int end) {
        std::vector<int> found;
        for (int i = std::max(first, 0); i < std::min<int>(end, std::ssize(items)); i++) {
            auto* song = dynamic_cast<SongBox*>(items[i].get());
            if (song != nullptr && !song->get_diffs().empty()) {
                found.push_back(i);
            }
        }
        return found;
    };
    // an open folder shares the wheel with the boxes around it: pick from the folder's own songs first
    std::vector<int> playable;
    if (inline_state && !inline_state->fading_out) {
        playable =
            playable_in(inline_state->first_song_index, inline_state->first_song_index + inline_state->songs_count);
    }
    if (playable.empty()) {
        playable = playable_in(0, std::ssize(items));
    }
    if (!playable.empty()) {
        const int target = playable[std::uniform_int_distribution<size_t>(0, playable.size() - 1)(rng)];
        if (target != open_index) {
            navigate(target - open_index, true);
        }
        return true;
    }

    // nothing playable on the wheel (genre list, empty collection): take one from the whole library
    if (!song_library.is_loaded()) {
        return false;
    }
    std::vector<fs::path> songs = song_library.snapshot()->songs_by_title();
    std::ranges::shuffle(songs, rng);
    static constexpr int JUMP_ATTEMPTS = 5;
    for (int i = 0; i < std::min<int>(std::ssize(songs), JUMP_ATTEMPTS); i++) {
        if (!jump_to_song_path(songs[i])) {
            continue;
        }
        auto* song = dynamic_cast<SongBox*>(get_current_item());
        if (song != nullptr && !song->get_diffs().empty()) {
            return true;
        }
    }
    return false;
}

void Navigator::setup_back_box(const fs::path& path, bool has_children, const BaseBox* from) {
    // The box that opened this folder is the authority on its genre and colours: a
    // folder without box.def gets them from its name or the gen3/gen4 tables, which
    // parse_box_def(path) alone does not see.
    if (!from) {
        for (auto& b : items) {
            if (b && b->path == path) {
                from = b.get();
                break;
            }
        }
    }
    BoxDef folder = parse_box_def(path);
    if (from) {
        folder.genre_index = from->genre_index;
    }
    // the loaders repeat a back box every ten songs; those wear the same genre
    inline_back_def = folder;
    if (has_children) {
        if (!reloading_roots) {
            items.clear();
        }
        if (std::ranges::contains(root_paths, path) || path == start_folder) {
            return;
        }
        items.push_back(make_back_box(path.parent_path(), &folder));
    } else {
        auto back = make_back_box(path.parent_path(), &folder);
        back->fade_in(400, 400);
        items.erase(items.begin() + open_index);
        items.insert(items.begin() + open_index, std::move(back));
    }
}

bool Navigator::is_directory(BaseBox* item) {
    if (item == nullptr) {
        return false;
    }
    if (dynamic_cast<FolderBox*>(item) != nullptr) {
        return true;
    }
    return !is_song(item) && fs::is_directory(item->path);
}

bool Navigator::is_song(BaseBox* item) {
    // What the box is, not what its path looks like.
    return dynamic_cast<SongBox*>(item) != nullptr;
}

BaseBox* Navigator::get_current_item() {
    if (items.empty()) {
        return nullptr;
    }
    return items[open_index].get();
}

bool Navigator::on_screen(float place) const {
    return place > -100 && place < (vertical_gallery ? tex.screen_height : tex.screen_width) + 100;
}

void Navigator::set_positions(bool init, float duration) {
    float num_boxes = items.size();
    const auto unseen = [this](int i, float target) {
        const BaseBox& box = *items[i];
        const float ride = vertical_gallery ? 0.0f : box.ride;
        return i != open_index && !on_screen(box.position + ride) && !on_screen(target + ride);
    };
    for (int i = 0; i < num_boxes; i++) {
        float offset = i - open_index;
        if (offset > num_boxes / 2) {
            offset -= num_boxes;
        } else if (offset < -num_boxes / 2) {
            offset += num_boxes;
        }

        float position;
        if (vertical_gallery) {
            const auto [base_spacing, expand_gap] = row_pitch();
            float center_y = 360 * tex.screen_scale;
            float fixed_x = 640 * tex.screen_scale;
            float horizontal_spacing = 30 * tex.screen_scale;
            if (const SkinInfo* curve = tex.get_skin_config(SC::SONG_SELECT_ROW_CURVE); curve && curve->x > 0) {
                horizontal_spacing = curve->x;
            }
            position = center_y + offset * base_spacing;
            if (offset > 0) {
                position += expand_gap;
            } else if (offset < 0) {
                position -= expand_gap;
            }
            items[i]->vertical = true;
            float new_cross = fixed_x + offset * horizontal_spacing;
            if (init || std::abs(position - items[i]->position) >= tex.screen_height) {
                items[i]->set_position(position);
                items[i]->snap_cross(new_cross);
            } else {
                items[i]->glide_cross(new_cross);
                if (unseen(i, position)) {
                    items[i]->move_unseen(position, duration);
                } else {
                    items[i]->move_box(position, duration);
                }
            }
        } else {
            position = slot_x(offset);
            items[i]->vertical = false;
            if (init || std::abs(position - items[i]->position) >= tex.screen_width) {
                items[i]->set_position(position);
            } else if (unseen(i, position)) {
                items[i]->move_unseen(position, duration);
            } else {
                items[i]->move_box(position, duration);
            }
        }
    }
}

std::pair<float, float> Navigator::row_pitch() const {
    float spacing = 120 * tex.screen_scale;
    float gap = 90 * tex.screen_scale;
    if (const SkinInfo* pitch = tex.get_skin_config(SC::SONG_SELECT_ROW_PITCH)) {
        if (pitch->x > 0) {
            spacing = pitch->x;
        }
        if (pitch->y > 0) {
            gap = pitch->y;
        }
    }
    return {spacing, gap};
}

float Navigator::box_pitch() const {
    return vertical_gallery ? row_pitch().first : 100 * tex.screen_scale;
}

std::optional<int> Navigator::offset_at(Vec2 world) const {
    if (items.empty()) {
        return std::nullopt;
    }
    int offset = 0;
    if (vertical_gallery) {
        const auto [spacing, gap] = row_pitch();
        const float d = world.y - (360 * tex.screen_scale);
        const float beyond = std::abs(d) - gap - (spacing / 2.0f);
        if (beyond > 0) {
            offset = (1 + static_cast<int>(beyond / spacing)) * (d < 0 ? -1 : 1);
        }
    } else {
        const TextureObject* band = tex.get_texture("box/folder_texture_left");
        if (band && (world.y < band->y[0] || world.y >= band->y[0] + band->y2[0])) {
            return std::nullopt;
        }
        const float pitch = box_pitch();
        const float open_left = slot_x(-1) + pitch;
        const float open_right = slot_x(1);
        if (world.x < open_left) {
            offset = static_cast<int>(std::floor((world.x - open_left) / pitch));
        } else if (world.x >= open_right) {
            offset = static_cast<int>((world.x - open_right) / pitch) + 1;
        }
    }
    // a short list leaves the far slots empty
    const auto count = static_cast<int>(items.size());
    for (int i = 0; i < count; i++) {
        float slot = static_cast<float>(i - open_index);
        if (slot > static_cast<float>(count) / 2) {
            slot -= static_cast<float>(count);
        } else if (slot < -static_cast<float>(count) / 2) {
            slot += static_cast<float>(count);
        }
        if (static_cast<int>(slot) == offset) {
            return offset;
        }
    }
    return std::nullopt;
}

float Navigator::slot_x(float offset) const {
    const float scale = tex.screen_scale;
    float position = (444 * scale) + (offset * 100 * scale);
    if (offset > 0) {
        position += 300 * scale;
    } else if (offset == 0) {
        position += 150 * scale;
    }
    return position;
}

void Navigator::navigate(int delta, bool snap) {
    if (items.empty() || inline_streaming) {
        return;
    }
    emit_wheel_event(WHEEL_EVENT_CURSOR_MOVE);
    items[open_index]->close_box();
    last_bg_genre_index = bg_genre_index;
    bg_genre_pending = false;
    const auto item_count = static_cast<int>(items.size());
    open_index = ((open_index + delta) % item_count + item_count) % item_count;
    bg_genre_index = items[open_index]->genre_index;
    set_positions(snap, 166);
    items[open_index]->expand_box();
    background_fade_change->start();
}

void Navigator::move_left() {
    navigate(-1, false);
}
void Navigator::move_right() {
    navigate(+1, false);
}
void Navigator::skip_left() {
    navigate(-10, true);
}
void Navigator::skip_right() {
    navigate(+10, true);
}

void Navigator::enter_diff_select() {
    items[open_index]->enter_box();
    for (int i = 0; i < items.size(); i++) {
        std::unique_ptr<BaseBox>& box = items[i];
        float duration = 800;
        float distance = (150 * tex.screen_scale);
        if (vertical_gallery) {
            float center_y = 360 * tex.screen_scale;
            bool on_screen = box->position > -100 && box->position < tex.screen_height + 100;
            if (on_screen && i != open_index) {
                if (box->position < center_y) {
                    box->move_box(-distance, duration);
                } else {
                    box->move_box(tex.screen_height + distance, duration);
                }
                box->fade_out();
            }
        } else {
            bool on_screen = box->position > -100 && box->position < tex.screen_width + 100;
            if (on_screen && i != open_index) {
                if (box->position < (594 * tex.screen_scale)) {
                    box->move_box(-distance, duration);
                } else {
                    box->move_box(tex.screen_width + distance, duration);
                }
                box->fade_out();
            }
        }
    }
    if (genre_bg.has_value()) {
        genre_bg->fade_out();
    }
}

void Navigator::exit_diff_select() {
    emit_wheel_event(WHEEL_EVENT_COURSE_BACK);
    items[open_index]->exit_box();
    set_positions(false, 500);
    for (auto& box : items) {
        box->fade_in(166);
    }
    if (genre_bg.has_value()) {
        genre_bg->fade_in();
    }
}

void Navigator::update(double current_ms) {
    if (genre_bg.has_value()) {
        genre_bg->update(current_ms);
    }
    if (inline_state && inline_state->fading_out && pending_inline_folder) {
        pending_inline_folder->update(current_ms);
    }
    background_move->update(current_ms);
    background_fade_change->update(current_ms);

    flush_pending_boxes();

    if (open_start_folder && !is_processing) {
        if (!items.empty() && items[open_index]->path == *open_start_folder) {
            load_current_directory(*open_start_folder);
        }
        open_start_folder.reset();
    }

    if (bg_genre_pending && !items.empty()) {
        GenreIndex cursor_genre = items[open_index]->genre_index;
        if (cursor_genre != bg_genre_index) {
            bg_genre_index = cursor_genre;
            last_bg_genre_index = cursor_genre;
        }
        if (loading_complete) {
            bg_genre_pending = false;
        }
    }

    if (pending_inline_path) {
        if (genre_bg.has_value() && genre_bg->popped_in() && !awaiting_diff_sort) {
            inline_state->saved_folder_box =
                std::unique_ptr<FolderBox>(static_cast<FolderBox*>(items[open_index].release()));
            setup_back_box(*pending_inline_path, false);

            is_inline = true;
            inline_state->songs_count = 0; // will be updated as boxes arrive
            genre_bg_start = genre_bg_end = open_index;
            pending_inline_path.reset();
            is_processing = false; // flush_pending_boxes will finalise
            inline_streaming = true;
        }
    }

    if (inline_state && inline_state->fading_out) {
        InlineState& state = *inline_state;
        int end = state.first_song_index + state.songs_count;

        bool all_done = true;
        for (int i = state.first_song_index; i < end; i++) {
            if (!items[i]->fade->is_finished || (genre_bg && !genre_bg->shut())) {
                all_done = false;
                break;
            }
        }

        if (all_done && swap_is_early(WHEEL_EVENT_CLOSE_BEGIN)) {
            all_done = false;
        }

        if (all_done) {
            pending_inline_folder = nullptr;
            close_open_song();
            items.erase(items.begin() + state.first_song_index, items.begin() + end);
            items.erase(items.begin() + state.folder_index);
            items.insert(items.begin() + state.folder_index, std::move(state.saved_folder_box));
            open_index = state.folder_index;
            inline_state.reset();
            for (const auto& box : items) {
                box->ride = 0.0f;
            }
            set_positions(true, 0);
            items[open_index]->exit_box();
            items[open_index]->fade_in(100, 400);
            if (genre_bg) {
                genre_bg->pop_out();
            } else {
                is_processing = false;
            }
            emit_wheel_event(WHEEL_EVENT_CLOSE_SWAP);
        }
    }

    if (genre_bg && genre_bg->is_done()) {
        genre_bg.reset();
        is_processing = false;
    }
    if (genre_bg && inline_state && !pending_inline_path && !inline_streaming && !inline_state->fading_out &&
        genre_bg->phase() == GenreBG::Phase::WAIT) {
        genre_bg->open_sides();
        is_processing = true;
    }

    SongBox::service_bgm_resume(current_ms);

    for (int i = 0; i < std::ssize(items); i++) {
        BaseBox& box = *items[i];
        const bool seen = on_screen(vertical_gallery ? box.position : box.box_x());
        if (!seen && i != open_index) {
            if (!on_screen(vertical_gallery ? box.move_target() : box.move_target() + box.ride)) {
                box.skip_move();
            }
            if (inline_streaming && std::isinf(box.position)) {
                continue;
            }
        }
        if (seen && !box.text_loaded) {
            box.load_text();
        } else if (!seen && i != open_index && box.text_loaded) {
            box.unload_text();
        }
        box.update(current_ms);
    }
    prepare_pictures();
    update_genre_edges();
}

void Navigator::update_genre_edges() {
    if (!genre_bg) {
        return;
    }
    const float pitch = 100 * tex.screen_scale;
    GenreBG::Span closed{445 * tex.screen_scale, 834 * tex.screen_scale};
    if (const SkinInfo* boundary = tex.get_skin_config(SC::SONG_SELECT_GENRE_BG_BOUNDARY);
        boundary && boundary->width > 0) {
        closed = {boundary->x, boundary->width};
    }
    const float center = (closed.left + closed.right) / 2.0f;
    GenreBG::Span live = closed;
    const auto count = static_cast<int>(items.size());
    const bool listed = !vertical_gallery && inline_state && !pending_inline_path && genre_bg_start <= genre_bg_end &&
                        genre_bg_end < count;
    genre_bg->wrap.reset();
    genre_bg->show_tab = true;
    if (listed) {
        constexpr float UNBOUNDED = 1e6f;
        const auto slot_offset = [&](int i) {
            int offset = i - open_index;
            if (offset > count / 2.0f) {
                offset -= count;
            } else if (offset < -count / 2.0f) {
                offset += count;
            }
            return offset;
        };
        const int first_offset = slot_offset(genre_bg_start);
        const int last_offset = slot_offset(genre_bg_end);
        const float first = items[genre_bg_start]->position + closed.left - pitch - slot_x(-1);
        const float last = items[genre_bg_end]->position + closed.right + pitch - slot_x(1);
        const bool inside = open_index >= genre_bg_start && open_index <= genre_bg_end;
        if (inside) {
            live.left = first_offset > 0 ? -UNBOUNDED : std::min(first, closed.left);
            live.right = last_offset < 0 ? UNBOUNDED : std::max(last, closed.right);
            if (genre_bg->phase() == GenreBG::Phase::OPEN) {
                if (first_offset > 0) {
                    genre_bg->wrap = GenreBG::Span{first, tex.screen_width + pitch};
                } else if (last_offset < 0) {
                    genre_bg->wrap = GenreBG::Span{-pitch, last};
                }
            }
        } else {
            genre_bg->show_tab = false;
            const bool around = first_offset > last_offset;
            live = {first, around ? UNBOUNDED : last};
            if (around) {
                genre_bg->wrap = GenreBG::Span{-pitch, last};
            }
        }
    }

    const GenreBG::Phase before = genre_bg->phase();
    genre_bg->set_edges(closed, live, pitch);
    const GenreBG::Phase phase = genre_bg->phase();
    if (before == GenreBG::Phase::OPENING && phase == GenreBG::Phase::OPEN) {
        is_processing = false;
        if (listed && !vertical_gallery) {
            enter_wrapped_boxes(center);
        }
    }

    if (vertical_gallery) {
        return;
    }

    const bool riding = listed && phase != GenreBG::Phase::OPEN;
    const int closed_count = count - (genre_bg_end - genre_bg_start);
    for (int i = 0; i < count; i++) {
        BaseBox& box = *items[i];
        box.ride = 0.0f;
        if (!riding || (i >= genre_bg_start && i <= genre_bg_end)) {
            continue;
        }
        const int after = ((i - genre_bg_end) % count + count) % count;
        const float offset = after <= closed_count / 2.0f ? after : after - closed_count;
        const float shift = offset > 0 ? genre_bg->right - closed.right : genre_bg->left - closed.left;
        box.ride = slot_x(offset) + shift - box.position;
    }
}

void Navigator::enter_wrapped_boxes(float center) {
    const auto count = static_cast<int>(items.size());
    const int closed_count = count - (genre_bg_end - genre_bg_start);
    set_positions(true, 0);
    for (int i = 0; i < count; i++) {
        if (i >= genre_bg_start && i <= genre_bg_end) {
            continue;
        }
        const int after = ((i - genre_bg_end) % count + count) % count;
        BaseBox& box = *items[i];
        const float to = box.position;
        if (after <= closed_count / 2.0f && to < center && to > -100 * tex.screen_scale) {
            box.set_position(-100 * tex.screen_scale);
            box.move_box(to, 500, 0, EaseType::Quadratic);
        }
    }
}

float Navigator::get_diff_fade_in() {
    SongBox* current_item = dynamic_cast<SongBox*>(get_current_item());
    if (!current_item || !current_item->diff_fade_in) {
        return 0.0f;
    }
    return current_item->diff_fade_in->attribute;
}

void Navigator::draw_background() {
    if (script && script->draw_background(this)) {
        return;
    }
    if (!t_background) { // a skin without box/background art
        return;
    }

    int width = t_background->width;
    for (int i = 0; i < width * 4; i += width) {
        tex.draw_texture(t_background, {.frame = static_cast<int>(last_bg_genre_index),
                                        .x = static_cast<float>(i - background_move->attribute)});
        tex.draw_texture(t_background, {.frame = static_cast<int>(bg_genre_index),
                                        .x = static_cast<float>(i - background_move->attribute),
                                        .fade = 1.0f - background_fade_change->attribute});
    }
}

void Navigator::draw() {
    if (!vertical_gallery && genre_bg.has_value() && script) {
        script->draw_genre_bg(&genre_bg.value());
    }
    const auto closed = [](const BaseBox& box) { return std::string_view(box.draw_state()) == "closed"; };
    // Scripts tell the open box by its path. Another one with that path (a folder's list repeats its back box) is drawn
    // in every frame, as what its drawing does to their notes counts.
    const BaseBox* const open = open_index >= 0 && open_index < std::ssize(items) && !closed(*items[open_index])
                                    ? items[open_index].get()
                                    : nullptr;
    for (auto& box : items) {
        if (script && on_screen(vertical_gallery ? box->position : box->box_x())) {
            if (!closed(*box) || (open != nullptr && box->path.native() == open->path.native())) {
                PROFILE_SCOPE_N("box, open");
                script->draw_box(box.get());
            } else if (platform_begin_moving_part(box->picture_number(), box->box_x(), box->box_y(),
                                                  box->fade->attribute)) {
                PROFILE_SCOPE_N("box, closed");
                script->draw_box(box.get());
                platform_end_part();
            }
        }
    }
}

void Navigator::draw_diff_select_bg() {
    if (open_index >= items.size()) {
        return;
    }
    BaseBox* box = items[open_index].get();
    if (script) {
        script->draw_box_bg(box);
    }
}

void Navigator::draw_score_history() {
    if (open_index < items.size() && dynamic_cast<SongBox*>(items[open_index].get()) != nullptr) {
        items[open_index]->draw_score_history();
    }
}

Statistics Navigator::get_statistics(const std::vector<fs::path>& paths, const std::stop_token& stop,
                                     const std::set<fs::path>* scope) {
    std::atomic<bool> cancelled{stop.stop_requested()};
    std::stop_callback cancellation(stop, [&cancelled] { cancelled = true; });
    Statistics stats;

    for (int course = 0; course <= 4; course++) {
        for (int level = 1; level <= 10; level++) {
            stats[course][level] = CourseStats{};
        }
    }

    if (!song_library.wait(cancelled)) {
        return stats;
    }

    std::vector<std::pair<fs::path, std::array<int, 5>>> songs;
    if (scope) {
        auto index = song_library.snapshot();
        for (const auto& song_path : *scope) {
            songs.emplace_back(song_path, index->course_levels(song_path));
        }
    } else {
        for (const fs::path& path : paths) {
            std::ranges::move(song_library.course_levels_in_subfolders(path, &cancelled), std::back_inserter(songs));
        }
    }

    const std::string player_1 = records_of(PlayerNum::P1);
    const std::string player_2 = records_of(PlayerNum::P2);

    for (const auto& [song_path, levels] : songs) {
        if (stop.stop_requested()) {
            break;
        }

        const auto& hashes = scores_manager.get_hashes(song_path);
        for (int course = 0; course <= 4; course++) {
            int level = levels[course];
            if (level < 1 || level > 10) {
                continue;
            }

            CourseStats& cs = stats[course][level];
            cs.total++;

            const std::string& hash = hashes[course];
            if (hash.empty()) {
                continue;
            }

            if (auto score = scores_manager.get_score(hash, course, player_1)) {
                cs.full_combos += score->crown >= Crown::FC;
                cs.clears += score->crown >= Crown::CLEAR;
            }
            if (player_2.empty()) {
                continue;
            }
            if (auto score = scores_manager.get_score(hash, course, player_2)) {
                cs.full_combos_2p += score->crown >= Crown::FC;
                cs.clears_2p += score->crown >= Crown::CLEAR;
            }
        }
    }
    return stats;
}

Navigator navigator;
