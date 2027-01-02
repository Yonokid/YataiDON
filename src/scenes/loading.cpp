#include "loading.h"

#include <fstream>
#include <unordered_set>

#include "../libs/file/filesystem.h"
#include "../libs/file/scores.h"
#include "../libs/file/script.h"
#include "../libs/global_data.h"
#include "../libs/input/input.h"
#include "../libs/network/online_songs.h"
#include "../libs/network/updater.h"
#include "../libs/parsers/song_parser.h"
#include "../libs/song_library.h"
#include "../libs/song_library_loader.h"
#include "../objects/song_select/file_navigator/navigator.h"
#include "../objects/song_select/song_select_script.h"
#include "../platform/platform.h"

void LoadingScreen::on_screen_start() {
    init_visuals();

    start_ms = get_current_ms();
    loading_complete = false;
    progress = 0.0f;
    const bool populate_library = get_song_library().begin_loading();
    try {
        loading_thread = std::thread(&LoadingScreen::load_song_hashes, this, populate_library);
    } catch (...) {
        if (populate_library) {
            get_song_library().fail_loading();
        }

        throw;
    }
}

// Loads this screen's textures/sounds and (re)grabs the texture pointers and
// geometry from the current skin. Split out of on_screen_start() so it can be
// run again after a skin update forces a skin reload.
void LoadingScreen::init_visuals() {
    tex.load_screen_textures("loading");
    audio.load_screen_sounds("loading");

    progress_bar.width = tex.screen_width * 0.43;
    progress_bar.height = 50 * tex.screen_scale;
    progress_bar.x = (tex.screen_width - progress_bar.width) / 2;
    progress_bar.y = tex.screen_height * 0.85;

    if (const SkinInfo* bar = tex.get_skin_config(SC::LOADING_PROGRESS_BAR); bar && bar->width > 0 && bar->height > 0) {
        progress_bar = {bar->x, bar->y, bar->width, bar->height};
    }

    double fade_ms = 1000;
    if (const SkinInfo* f = tex.get_skin_config(SC::LOADING_FADE_MS); f && f->x > 0) {
        fade_ms = f->x;
    }
    fade_in = std::make_unique<FadeAnimation>(fade_ms, 0.0, false, false, 1.0);
    allnet_indicator.emplace();
    t_warning = tex.get_texture("kidou/warning");

    countdown_ms = 0.0;
    if (tex.options[SCO::LOADING_COUNTDOWN] && script_manager.lua) {
        sol::protected_function require = (*script_manager.lua)["require"];
        auto r = require("loading/loading_countdown");
        if (r.valid() && r.get_type() == sol::type::table) {
            sol::table module = r;
            countdown_ms = module.get_or("seconds", 0.0) * 1000.0;
        }
    }
    has_countdown = countdown_ms > 0.0;
}

static constexpr const char* NAVIGATION_FILES = "cache/song_folders.txt";

static void describe_chart(const fs::path& chart, SongCacheEntry& entry) {
    SongParser parser(chart);
    if (auto mirrored = online_songs::chart_hashes(chart)) {
        entry.hashes = *mirrored;
    } else if (chart.extension() == ".osu") {
        entry.hashes[0] = parser.get_diff_hash(0);
    } else {
        for (const auto& [course, course_data] : parser.metadata.course_data) {
            if (course < 0 || course >= static_cast<int>(entry.hashes.size())) {
                continue;
            }
            entry.hashes[course] = parser.get_diff_hash(course);
        }
    }
    entry.browse = parser.browse_data();
    auto metadata = song_metadata_from(parser.metadata);
    entry.title = std::move(metadata.title);
    entry.subtitle = std::move(metadata.subtitle);
    entry.titles = std::move(metadata.titles);
    entry.subtitles = std::move(metadata.subtitles);
    entry.levels = metadata.levels;
}

void LoadingScreen::cache_online_songs(std::unordered_map<std::string, SongCacheEntry>& cache) {
    const std::vector<fs::path> charts = online_songs::listed_charts(global_data.config->paths.tja_path);
    std::unordered_set<std::string> listed;
    std::vector<std::pair<std::string, SongCacheEntry>> changed;
    for (const fs::path& chart : charts) {
        const auto u8 = chart.u8string();
        std::string path(u8.begin(), u8.end());
        const int64_t version = online_songs::listed_version(chart).value_or(0);
        if (const auto row = cache.find(path); row == cache.end() || row->second.mtime != version) {
            changed.emplace_back(path, SongCacheEntry{});
            changed.back().second.mtime = version;
        }
        listed.insert(std::move(path));
    }
    std::vector<std::string> gone;
    for (const auto& [path, entry] : cache) {
        if (online_songs::is_mirrored(path) && !listed.contains(path)) {
            gone.push_back(path);
        }
    }
    if ((changed.empty() && gone.empty()) || !scores_manager.begin_transaction()) {
        return;
    }
    for (const std::string& path : gone) {
        cache.erase(path);
        scores_manager.remove_song_cache(path);
    }

    std::atomic<size_t> next = 0, done = 0;
    const auto describe = [&] {
        for (size_t i; !cancelled && (i = next.fetch_add(1)) < changed.size();) {
            auto& [path, entry] = changed[i];
            try {
                describe_chart(fs::path(std::u8string(path.begin(), path.end())), entry);
            } catch (const std::exception& error) {
                spdlog::warn("Failed to parse song {}: {}", path, error.what());
                path.clear();
            }
            progress = static_cast<float>(++done) / changed.size();
        }
    };
    {
        std::vector<std::jthread> threads;
        try {
            for (unsigned i = 1; i < std::clamp(std::thread::hardware_concurrency(), 2u, 8u); i++) {
                const OptionalThreads fewer_will_do;
                threads.emplace_back(describe);
            }
        } catch (const std::system_error&) { // no thread left: this one does the rest
        }
        describe();
    }
    size_t stored = 0;
    for (auto& [path, entry] : changed) {
        if (!path.empty() && !entry.browse.empty()) {
            scores_manager.store_song_cache(path, entry);
            cache.insert_or_assign(path, std::move(entry));
            stored++;
        }
    }
    scores_manager.commit();
    spdlog::info("Online songs: {} of {} charts new in the song cache, {} taken out", stored, charts.size(),
                 gone.size());
}

void LoadingScreen::load_song_hashes(bool populate_library) {
    try {
        if (!populate_library) {
            const std::atomic<bool> cancel{false};
            get_song_library().wait(cancel);
            populate_library = get_song_library().begin_loading();
        }

        online_songs::sync(global_data.config->paths.song_manifests, progress);
        progress = 0.0f;

        std::unordered_map<std::string, SongCacheEntry> cache = scores_manager.load_song_cache();
        std::error_code list_error;
        const bool can_trust = online_songs::listed_charts(global_data.config->paths.tja_path).empty() ||
                               fs::exists(NAVIGATION_FILES, list_error);
        if (!cache.empty() && can_trust && platform_song_cache_use() == SongCacheUse::TRUST) {
            std::vector<fs::path> known;
            known.reserve(cache.size());
            if (std::ifstream list{fs::path(NAVIGATION_FILES)}) {
                for (std::string line; std::getline(list, line);) {
                    if (!line.empty() && !online_songs::is_mirrored(line)) {
                        known.emplace_back(std::u8string(line.begin(), line.end()));
                    }
                }
            }
            const bool have_folders = !known.empty();
            for (fs::path& file : online_songs::listed_folder_files(global_data.config->paths.tja_path)) {
                known.push_back(std::move(file));
            }
            cache_online_songs(cache);
            // Of two copies of a chart the one on the storage counts, which needs no download: it is bound last.
            for (const auto& [path, entry] : cache) {
                if (online_songs::is_mirrored(path)) {
                    scores_manager.add_path_binding(fs::path(std::u8string(path.begin(), path.end())), entry.hashes);
                }
            }
            for (const auto& [path, entry] : cache) {
                const fs::path file(std::u8string(path.begin(), path.end()));
                if (!online_songs::is_mirrored(path)) {
                    scores_manager.add_path_binding(file, entry.hashes);
                }
                const fs::path extension = file.extension();
                if (populate_library && (extension == ".tja" || extension == ".osu")) {
                    get_song_library().add(
                        file, SongMetadata{entry.title, entry.subtitle, entry.titles, entry.subtitles, entry.levels});
                }
            }
            if (have_folders) {
                for (const auto& [path, entry] : cache) {
                    known.emplace_back(std::u8string(path.begin(), path.end()));
                }
                use_known_song_files(global_data.config->paths.tja_path, std::move(known));
            }
            spdlog::info("Song scan: {} files taken from the cache as they are", cache.size());
            scores_manager.keep_song_cache(std::move(cache));
            if (populate_library) {
                get_song_library().finish_loading();
            }
            load_navigator();
            loading_complete = true;
            return;
        }
        const float listing_share = cache.empty() ? 0.0f : 0.5f;
        float read_from = listing_share;
        const auto check_cancelled = [&] {
            if (cancelled) {
                throw std::runtime_error("closed during the song scan");
            }
        };
        const auto advance_to = [&](float share) { progress = std::max(progress.load(), share); };
        songs = get_song_files(
            global_data.config->paths.tja_path,
            [&](size_t found) {
                check_cancelled();
                if (!cache.empty()) {
                    advance_to(listing_share * std::min(1.0f, static_cast<float>(found) / cache.size()));
                }
            },
            [&](float unpacked) {
                check_cancelled();
                read_from = listing_share + (1.0f - listing_share) * 0.5f;
                advance_to(listing_share + (read_from - listing_share) * unpacked);
            });
        std::atomic<int> songs_loaded = 0;
        const unsigned thread_count = std::clamp(std::thread::hardware_concurrency(), 2u, 8u);
        std::mutex scores_mutex;

        std::vector<std::pair<std::string, SongCacheEntry>> fresh;
        std::atomic<int> cache_hits = 0;

        std::atomic<size_t> next_song = 0;
        auto worker = [&] {
            for (size_t i; !cancelled && (i = next_song.fetch_add(1)) < songs.size();) {
                auto u8 = songs[i].u8string();
                const std::string path(u8.begin(), u8.end());

                std::error_code ec;
                SongCacheEntry stamp;
                if (const auto version = online_songs::listed_version(songs[i])) {
                    stamp.mtime = *version;
                } else if (!platform_file_stamp(songs[i], stamp.mtime, stamp.size)) {
                    const auto mtime = std::filesystem::last_write_time(songs[i], ec);
                    if (ec) {
                        spdlog::error("Could not stat {}: {}", path, ec.message());
                        continue;
                    }
                    const auto size = std::filesystem::file_size(songs[i], ec);
                    stamp.mtime = static_cast<int64_t>(mtime.time_since_epoch().count());
                    stamp.size = ec ? -1 : static_cast<int64_t>(size);
                }

                auto cached = cache.find(path);
                const bool from_cache =
                    cached != cache.end() && cached->second.mtime == stamp.mtime && cached->second.size == stamp.size;
                if (from_cache) {
                    cache_hits++;
                } else {
                    try {
                        spdlog::debug("Parsing song: {}", path);
                        describe_chart(songs[i], stamp);
                    } catch (const std::exception& e) {
                        spdlog::error("Failed to parse song {}: {}", path, e.what());
                        continue;
                    }
                }

                try {
                    const bool in_library = populate_library && is_library_song_file(songs[i]);
                    std::scoped_lock lock(scores_mutex);
                    const SongCacheEntry& meta = from_cache ? cached->second : stamp;
                    scores_manager.add_path_binding(songs[i], meta.hashes);
                    if (in_library) {
                        get_song_library().add(songs[i], SongMetadata{meta.title, meta.subtitle, meta.titles,
                                                                      meta.subtitles, meta.levels});
                    }
                    if (!from_cache) {
                        fresh.emplace_back(path, std::move(stamp));
                    }

                    progress = read_from + (1.0f - read_from) * ++songs_loaded / songs.size();
                } catch (const std::exception& e) {
                    spdlog::error("Failed to record song {}: {}", path, e.what());
                }
            }
        };

        scores_manager.begin_transaction();
        std::vector<std::jthread> threads;
        for (unsigned i = 0; i < thread_count && i < songs.size(); i++) {
            try {
                threads.emplace_back(worker);
            } catch (const std::system_error& e) {
                spdlog::warn("Song scan: only {} of {} threads started: {}", i, thread_count, e.what());
                worker();
                break;
            }
        }
        for (auto& t : threads) {
            t.join();
        }
        if (cancelled) {
            throw std::runtime_error("closed during the song scan");
        }

        for (const auto& [path, entry] : fresh) {
            scores_manager.store_song_cache(path, entry);
        }
        // forget files that are gone, so the table does not grow with deleted songs
        if (!cache.empty()) {
            std::unordered_set<std::string> present;
            present.reserve(songs.size());
            for (const auto& song : songs) {
                auto u8 = song.u8string();
                present.emplace(u8.begin(), u8.end());
            }
            for (const auto& [path, entry] : cache) {
                if (!present.contains(path)) {
                    scores_manager.remove_song_cache(path);
                }
            }
        }
        scores_manager.commit();
        spdlog::info("Song scan: {} files, {} from cache, {} parsed", songs.size(), cache_hits.load(), fresh.size());
        if (platform_song_cache_use() != SongCacheUse::SCAN) {
            scores_manager.keep_song_cache(scores_manager.load_song_cache());
            std::error_code ec;
            fs::create_directories(fs::path(NAVIGATION_FILES).parent_path(), ec);
            if (std::ofstream list{fs::path(NAVIGATION_FILES), std::ios::trunc}) {
                for (const fs::path& file : scanned_navigation_files()) {
                    const auto u8 = file.u8string();
                    list << std::string(u8.begin(), u8.end()) << '\n';
                }
            }
        }

        if (populate_library) {
            get_song_library().finish_loading();
        }

        if (!cancelled) {
            load_navigator();
        }
    } catch (const std::exception& e) {
        scores_manager.rollback();
        if (populate_library) {
            get_song_library().fail_loading();
        }

        spdlog::error("Loading failed: {}", e.what());
    }
    loading_complete = true;
}

void LoadingScreen::load_navigator() {
    navigator.preload(global_data.config->paths.tja_path);
}

Screens LoadingScreen::on_screen_end(Screens next_screen) {
    if (loading_thread.joinable()) {
        loading_thread.join();
    }
    return Screen::on_screen_end(next_screen);
}

std::optional<Screens> LoadingScreen::update() {
    Screen::update();
    if (allnet_indicator) {
        allnet_indicator->update(get_current_ms());
    }

    if (is_l_don_pressed() || is_r_don_pressed()) {
        skip_requested = true;
    }

    if (!skin_reloaded && loading_complete && skin_updater.finished() && skin_updater.updated_this_pass()) {
        skin_reloaded = true;
        spdlog::info("Skin update applied; reloading skin before leaving the loading screen");
        try {
            allnet_indicator.reset();
            t_warning = nullptr;
            has_countdown = false;
            drop_other_screens_for_skin_reload();
            navigator.reset_for_skin_reload();
            unload_skin();
            load_skin();
            reload_skin_screens();
        } catch (const std::exception& e) {
            spdlog::error("Skin reload after update failed: {}", e.what());
        }
        init_visuals();
    }

    const bool skin_updater_blocking = skin_updater.applying_updates();

    if (loading_complete && !fade_in->isStarted() && !skin_updater_blocking &&
        (skip_requested || get_current_ms() - start_ms >= countdown_ms)) {
        fade_in->start();
    }

    fade_in->update(get_current_ms());
    if (fade_in->is_finished) {
#ifdef __EMSCRIPTEN__
        return on_screen_end(Screens::ENTRY);
#else
        if (global_data.needs_onboarding) {
            return on_screen_end(Screens::ONBOARDING);
        }
        return on_screen_end(Screens::TITLE);
#endif
    }

    return std::nullopt;
}

void LoadingScreen::draw() {
    draw_rectangle(0, 0, tex.screen_width, tex.screen_height, Color::BLACK);

    draw_rectangle(progress_bar, Color(101, 0, 0, 255));

    float clamped_progress = std::max(0.0f, std::min(1.0f, progress.load()));
    Rect fill = progress_bar;
    fill.width *= clamped_progress;
    if (fill.width > 0) {
        draw_rectangle(fill, Color::RED);
    }
    tex.draw_texture(t_warning);

    if (has_countdown) {
        sol::protected_function draw_countdown =
            cached_skin_module_fn("loading/loading_countdown", "draw", "__loading_countdown_draw");
        if (draw_countdown.valid()) {
            auto r = draw_countdown(std::max(0.0, countdown_ms - (get_current_ms() - start_ms)));
            if (!r.valid()) {
                sol::error err = r;
                spdlog::error("Lua error in loading_countdown.draw: {}", err.what());
            }
        }
    }

    draw_rectangle(0, 0, tex.screen_width, tex.screen_height, fade(Color::WHITE, fade_in->attribute));
    if (allnet_indicator) {
        allnet_indicator->draw();
    }
}
