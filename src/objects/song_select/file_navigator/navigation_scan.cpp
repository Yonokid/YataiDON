#include "navigation_scan.h"

#include <algorithm>
#include <cctype>
#include <cwchar>
#include <map>
#include <mutex>
#include <vector>

#include "../../../libs/file/filesystem.h"
#include "../../../platform/platform_windows.h"
#ifdef SUPPORT_FUMEN
#include "../../../libs/optional/gen3.h"
#include "../../../libs/optional/gen4.h"
#endif

namespace fs = std::filesystem;

namespace navigation_scan {

    fs::path find_box_def_folder(const fs::path& song_path) {
        fs::path current = song_path.parent_path();
        while (!current.empty() && current != current.parent_path()) {
            if (fs::exists(current / "box.def")) {
                return current;
            }

            current = current.parent_path();
        }

        return fs::path{};
    }

    bool is_gen4_root(const fs::path& path) {
#ifdef SUPPORT_FUMEN
        std::error_code ec;
        if (!fs::is_directory(path, ec)) {
            return false;
        }

        return gen4::find_data_root(path) == path && gen4::library_for(path) != nullptr;
#else
        (void)path;
        return false;
#endif
    }

    bool is_gen3_root(const fs::path& path) {
#ifdef SUPPORT_FUMEN
        std::error_code ec;
        if (!fs::is_directory(path, ec)) {
            return false;
        }

        return gen3::find_data_root(path) == path && gen3::library_for(path) != nullptr;
#else
        (void)path;
        return false;
#endif
    }

    fs::path gen3_root_at(const fs::path& path) {
#ifdef SUPPORT_FUMEN
        if (is_gen3_root(path)) {
            return path;
        }

        fs::path nested = path / "USRDIR" / "data";
        if (is_gen3_root(nested)) {
            return nested;
        }

        return {};
#else
        (void)path;
        return {};
#endif
    }

    fs::path first_osu_chart(const fs::path& folder) {
        if (!fs::is_directory(folder)) {
            return {};
        }

        try {
            for (const auto& entry : fs::directory_iterator(folder)) {
                if (entry.path().extension() == ".osu" && entry.is_regular_file()) {
                    return entry.path();
                }
            }
        } catch (...) {
        }

        return {};
    }

    bool is_osu_song_folder(const fs::path& path) {
        return !first_osu_chart(path).empty();
    }

    namespace {
        constexpr size_t LOOKED_INTO = 4;

        std::mutex new_folders_mutex;
        std::map<std::string, NewFolder> new_folders;

        struct Listing {
            bool has_definition = false;
            bool has_osu = false;
            int charts = 0;
            std::vector<fs::path> folders;
        };

        Listing list_folder(const fs::path& path) {
            Listing listing;
            std::error_code ec;
            for (fs::directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec)) {
                std::error_code type_ec;
                if (it->is_directory(type_ec)) {
                    listing.folders.push_back(it->path());
                    continue;
                }
                const auto extension = it->path().extension();
                listing.has_osu |= extension == ".osu";
                listing.charts += extension == ".tja" || extension == ".osu";
                auto name = it->path().filename().string();
                std::ranges::transform(name, name.begin(), [](unsigned char c) { return std::tolower(c); });
                listing.has_definition |= name == "box.def";
            }
            return listing;
        }
    } // namespace

    NewFolder look_into(const fs::path& folder) {
        if (auto known = looked_into(folder)) {
            return *known;
        }

        const Listing own = list_folder(folder);
        NewFolder result;
        result.has_definition = own.has_definition;
        bool charts_below = false;
        for (size_t i = 0; i < std::min(own.folders.size(), LOOKED_INTO) && !result.has_children; i++) {
            const Listing inner = list_folder(own.folders[i]);
            result.has_definition |= inner.has_definition;
            result.has_children = inner.has_definition || inner.has_osu;
            charts_below |= inner.charts > 0;
        }
        result.is_pack = own.charts == 0 && charts_below;
        result.songs = own.charts + (result.has_children || !charts_below ? 0 : static_cast<int>(own.folders.size()));

        std::scoped_lock lock(new_folders_mutex);
        return new_folders[folder.string()] = result;
    }

    std::optional<NewFolder> looked_into(const fs::path& folder) {
        std::scoped_lock lock(new_folders_mutex);
        const auto found = new_folders.find(folder.string());
        return found != new_folders.end() ? std::optional(found->second) : std::nullopt;
    }

    void forget_new_folders() {
        std::scoped_lock lock(new_folders_mutex);
        new_folders.clear();
    }

    bool FolderScanner::has_def_file(const std::filesystem::path& path) {
        std::string key = path.string();
        {
            auto it = def_file_cache.find(key);
            if (it != def_file_cache.end()) {
                return it->second;
            }
        }

        auto remember = [&](bool result) {
            if (!stop.stop_requested()) {
                def_file_cache[key] = result;
            }

            return result;
        };

#ifndef SUPPORT_FUMEN
        if (auto scanned = get_scanned_folder_state(path)) {
            return remember(scanned->has_definition);
        }
        if (is_unknown_song_folder(path)) {
            return remember(look_into(path).has_definition);
        }
#endif

        std::error_code ec;
        if (fs::exists(path / "box.def", ec)) {
            return remember(true);
        }

        for (const auto& entry : fs::directory_iterator(path, fs::directory_options::skip_permission_denied, ec)) {
            if (stop.stop_requested()) {
                return false;
            }

            if (!entry.is_directory(ec)) {
                continue;
            }

            if (is_gen4_root(entry.path()) || !gen3_root_at(entry.path()).empty()) {
                continue;
            }

            if (has_def_file(entry.path())) {
                return remember(true);
            }
        }

        return remember(false);
    }

    bool FolderScanner::has_child_folders(const fs::path& path) {
        const std::string key = path.string();
        {
            if (auto it = child_folders_cache.find(key); it != child_folders_cache.end()) {
                return it->second;
            }
        }

        const bool result = scan_child_folders(path);
        if (!stop.stop_requested()) {
            child_folders_cache[key] = result;
        }

        return result;
    }

    bool FolderScanner::scan_child_folders(const fs::path& path) {
#ifndef SUPPORT_FUMEN
        if (auto scanned = get_scanned_folder_state(path)) {
            return scanned->has_children;
        }
        if (is_unknown_song_folder(path)) {
            return look_into(path).has_children;
        }
#endif
#ifdef SUPPORT_FUMEN
        if (gen4::genre_of_path(path) >= 0) {
            return false;
        }

        if (!gen3::genre_of_path(path).empty()) {
            return false;
        }
#endif
        if (is_gen4_root(path) || is_gen3_root(path)) {
            return true;
        }

#ifdef _WIN32
        // The same checks from one listing per child folder: the portable loop listed each child twice and
        // stat'ed it about six times, which took most of a second for a genre of several hundred songs.
        std::vector<Win32DirEntry> entries;
        if (!win32_list_dir(path, entries)) {
            throw fs::filesystem_error("cannot open directory", path,
                                       std::make_error_code(std::errc::no_such_file_or_directory));
        }

        auto named = [](const Win32DirEntry& e, const wchar_t* name) { return _wcsicmp(e.name.c_str(), name) == 0; };
        for (const Win32DirEntry& entry : entries) {
            if (stop.stop_requested()) {
                return false;
            }

            if (!entry.is_dir) {
                continue;
            }

            const fs::path child = path / entry.name;
            std::vector<Win32DirEntry> inner;
            if (!win32_list_dir(child, inner)) {
                continue;
            }

            bool has_fumen = false, has_usrdir = false;
            for (const Win32DirEntry& e : inner) {
                if (stop.stop_requested()) {
                    return false;
                }

                if (named(e, L"box.def")) {
                    return true; // has_def_file
                }

                if (!e.is_dir) {
                    if (fs::path(e.name).extension() == ".osu") {
                        return true; // is_osu_song_folder
                    }
                } else if (named(e, L"fumen")) {
                    has_fumen = true;
                } else if (named(e, L"USRDIR")) {
                    has_usrdir = true;
                }
            }

            // a data root has a fumen folder (gen3 may sit under USRDIR/data)
            if ((has_fumen || has_usrdir) && (is_gen4_root(child) || !gen3_root_at(child).empty())) {
                return true;
            }

            // has_def_file: a box.def further down, not inside a data root
            for (const Win32DirEntry& e : inner) {
                if (stop.stop_requested()) {
                    return false;
                }

                if (!e.is_dir) {
                    continue;
                }

                const fs::path sub = child / e.name;
                if (is_gen4_root(sub) || !gen3_root_at(sub).empty()) {
                    continue;
                }

                if (has_def_file(sub)) {
                    return true;
                }
            }
        }

        return false;
#else
        for (const auto& entry : fs::directory_iterator(path)) {
            if (stop.stop_requested()) {
                return false;
            }

            if ((fs::is_directory(entry.path()) && has_def_file(entry.path())) || is_osu_song_folder(entry.path()) ||
                is_gen4_root(entry.path()) || !gen3_root_at(entry.path()).empty()) {
                return true;
            }
        }

        return false;
#endif
    }

    void FolderScanner::remember_child_folders(const fs::path& path, bool has_children) {
        child_folders_cache[path.string()] = has_children;
    }

    void FolderScanner::clear() {
        def_file_cache.clear();
        child_folders_cache.clear();
    }
} // namespace navigation_scan
