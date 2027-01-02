#include "filesystem.h"

#include <rapidjson/prettywriter.h>
#include <rapidjson/stringbuffer.h>

#include "miniz.h" // IWYU pragma: keep
#ifdef SUPPORT_FUMEN
#include "../optional/gen3.h"
#include "../optional/gen4.h"
#endif
#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <spdlog/spdlog.h>
#include <sys/stat.h>
#include <thread>
#include <unordered_set>
#include <vector>

#include "../../platform/platform.h"
#include "../../platform/platform_windows.h"
#include "../asset_cache.h"
#include "../encoding.h"
#include "../gfx.h"
#include "../network/online_songs.h"
#include "../parsers/osu.h"

namespace {

    // Paths come from one completed scan. Consumers can count charts and collections
    // without walking the same directories again while a menu is being rendered.
    class SongFileSnapshot {
        using Path = std::filesystem::path;
        std::vector<Path> roots;
        std::vector<Path> files;
        std::vector<Path> definitions;
        std::vector<Path> osu_parent_folders;
        bool complete;

        static void normalize(Path& path) {
            path = path.lexically_normal();
            if (!path.empty() && path.filename().empty()) {
                path = path.parent_path();
            }
        }

        static bool within(const Path& path, const Path& root) {
            if (root == ".") {
                return !path.is_absolute() && !path.empty() && *path.begin() != "..";
            }
            auto p = path.begin();
            for (auto r = root.begin(); r != root.end(); ++r, ++p) {
                if (p == path.end() || *p != *r) {
                    return false;
                }
            }
            return !root.empty();
        }

        bool covers(const Path& path) const {
            if (std::ranges::none_of(roots, [&](const auto& root) { return within(path, root); })) {
                return false;
            }
            if (complete || path == ".") {
                return true;
            }
            const auto first = std::ranges::lower_bound(files, path);
            return first != files.end() && within(*first, path);
        }

    public:
        SongFileSnapshot(std::vector<Path> roots, std::vector<Path> files, bool complete)
            : roots(std::move(roots)), files(std::move(files)), complete(complete) {
            for (auto& path : this->roots) {
                normalize(path);
            }
            for (auto& path : this->files) {
                normalize(path);
            }
            std::ranges::sort(this->files);
            const auto duplicates = std::ranges::unique(this->files);
            this->files.erase(duplicates.begin(), duplicates.end());
            for (const auto& file : this->files) {
                if (file.filename() == "box.def") {
                    definitions.push_back(file);
                } else if (file.extension() == ".osu") {
                    const auto directory = file.parent_path();
                    auto parent = directory.parent_path();
                    if (!directory.empty() && directory != parent) {
                        osu_parent_folders.push_back(parent.empty() ? Path(".") : std::move(parent));
                    }
                }
            }
            std::ranges::sort(osu_parent_folders);
            osu_parent_folders.erase(std::ranges::unique(osu_parent_folders).begin(), osu_parent_folders.end());
        }

        bool unknown(Path path) const {
            normalize(path);
            return !complete && !covers(path);
        }

        std::optional<ScannedFolderState> folder_state(Path path) const {
            normalize(path);
            if (!covers(path)) {
                return std::nullopt;
            }
            auto definition = std::ranges::lower_bound(definitions, path);
            const bool has_definition = definition != definitions.end() && within(*definition, path);
            if (has_definition &&
                (definition->parent_path() == path || (path == "." && definition->parent_path().empty()))) {
                ++definition;
            }
            const bool has_children = (definition != definitions.end() && within(*definition, path)) ||
                                      std::ranges::binary_search(osu_parent_folders, path);
            return ScannedFolderState{has_definition, has_children};
        }

        std::optional<std::vector<Path>> under(Path path) const {
            normalize(path);
            if (!covers(path)) {
                return std::nullopt;
            }
            if (path == ".") {
                std::vector<Path> result;
                for (const auto& file : files) {
                    if (within(file, path)) {
                        result.push_back(file);
                    }
                }
                return result;
            }
            // A folder's descendants form one contiguous range in component-wise path order.
            const auto first = std::ranges::lower_bound(files, path);
            const auto last =
                std::partition_point(first, files.end(), [&](const Path& file) { return within(file, path); });
            return std::vector<Path>(first, last);
        }
    };

    // Native directory entries have no links. Keep I/O concurrency bounded rather
    // than spawning a thread for every directory in a large chart library.
    template<class List>
    std::optional<std::vector<PlatformFileEntry>> walk_native_directories(std::vector<PlatformFileEntry> root,
                                                                          List list, unsigned workers = 3) {
        std::mutex mutex;
        std::condition_variable wake;
        std::deque<std::filesystem::path> pending;
        std::vector<PlatformFileEntry> files;
        unsigned active = 0;
        bool failed = false;
        auto append = [&](std::vector<PlatformFileEntry>& entries) {
            for (auto& entry : entries) {
                if (entry.directory) {
                    pending.push_back(std::move(entry.path));
                } else {
                    files.push_back(std::move(entry));
                }
            }
        };
        append(root);
        auto run = [&] {
            for (;;) {
                std::filesystem::path path;
                {
                    std::unique_lock lock(mutex);
                    wake.wait(lock, [&] { return failed || !pending.empty() || active == 0; });
                    if (failed || (pending.empty() && active == 0)) {
                        return;
                    }
                    path = std::move(pending.front());
                    pending.pop_front();
                    ++active;
                }
                std::vector<PlatformFileEntry> entries;
                bool ok = false;
                try {
                    ok = list(path, entries);
                } catch (...) {
                    ok = false;
                }
                {
                    std::scoped_lock lock(mutex);
                    failed |= !ok;
                    if (ok && !failed) {
                        try {
                            append(entries);
                        } catch (...) {
                            failed = true;
                        }
                    }
                    --active;
                }
                wake.notify_all();
            }
        };
        std::vector<std::thread> threads;
        try {
            for (unsigned i = 0; i < std::max(1u, workers); ++i) {
                threads.emplace_back(run);
            }
        } catch (...) {
            {
                std::scoped_lock lock(mutex);
                failed = true;
            }
            wake.notify_all();
        }
        for (auto& thread : threads) {
            thread.join();
        }
        if (failed) {
            return std::nullopt;
        }
        std::ranges::sort(files, {}, &PlatformFileEntry::path);
        return files;
    }

    std::mutex snapshot_mutex;
    std::shared_ptr<const SongFileSnapshot> song_file_snapshot;
    std::vector<std::filesystem::path> navigation_files; // of the last scan, under snapshot_mutex
} // namespace

std::vector<fs::path> scanned_navigation_files() {
    std::scoped_lock lock(snapshot_mutex);
    return navigation_files;
}

void use_known_song_files(const std::vector<fs::path>& roots, std::vector<fs::path> files) {
    auto snapshot = std::make_shared<SongFileSnapshot>(roots, std::move(files), false);
    std::scoped_lock lock(snapshot_mutex);
    song_file_snapshot = std::move(snapshot);
}

std::optional<std::vector<fs::path>> get_scanned_song_entries(const fs::path& directory) {
    std::shared_ptr<const SongFileSnapshot> snapshot;
    {
        std::scoped_lock lock(snapshot_mutex);
        snapshot = song_file_snapshot;
    }
    return snapshot ? snapshot->under(directory) : std::nullopt;
}

void forget_scanned_song_files() {
    std::scoped_lock lock(snapshot_mutex);
    song_file_snapshot.reset();
}

std::optional<ScannedFolderState> get_scanned_folder_state(const fs::path& directory) {
    std::shared_ptr<const SongFileSnapshot> snapshot;
    {
        std::scoped_lock lock(snapshot_mutex);
        snapshot = song_file_snapshot;
    }
    return snapshot ? snapshot->folder_state(directory) : std::nullopt;
}

bool is_unknown_song_folder(const fs::path& directory) {
    std::shared_ptr<const SongFileSnapshot> snapshot;
    {
        std::scoped_lock lock(snapshot_mutex);
        snapshot = song_file_snapshot;
    }
    return snapshot && snapshot->unknown(directory);
}

void set_working_directory_to_executable() {
    const std::filesystem::path exe_dir = platform_get_working_directory();
    if (exe_dir.empty()) {
        return;
    }
    std::error_code ec;
    std::filesystem::current_path(exe_dir, ec);
    if (ec) {
        spdlog::error("Failed to set working directory to {}: {}", exe_dir.string(), ec.message());
        return;
    }
    spdlog::info("Working directory set to: {}", exe_dir.string());
}

static bool resolve_safe_extract_path(const fs::path& base_dir, const fs::path& canonical_base_dir,
                                      const std::string& entry_name, fs::path& out_file) {
    const fs::path base = base_dir.lexically_normal();
    out_file = (base / utf8_from_utf8_or_sjis(entry_name)).lexically_normal();
    const fs::path rel = out_file.lexically_relative(base);
    if (rel.empty() || *rel.begin() == "..") {
        return false;
    }

    std::error_code ec;
    fs::create_directories(out_file.parent_path(), ec);

    fs::path canonical_parent = fs::canonical(out_file.parent_path(), ec);
    if (ec) {
        return false;
    }
    const fs::path parent_rel = canonical_parent.lexically_relative(canonical_base_dir);
    return !(parent_rel.empty() || *parent_rel.begin() == "..");
}

namespace {
    std::string lower(std::string text) {
        std::ranges::transform(text, text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return text;
    }

    // `report` may throw to end the extraction. That must not unwind through the archive reader's C code, so the
    // exception waits here until the reader has returned.
    struct EntryWriter {
        std::ofstream& out;
        const std::function<void(size_t)>& report;
        std::exception_ptr stopped;
    };

    size_t write_entry(void* opaque, mz_uint64, const void* data, size_t bytes) {
        auto& writer = *static_cast<EntryWriter*>(opaque);
        try {
            writer.out.write(static_cast<const char*>(data), static_cast<std::streamsize>(bytes));
            writer.report(bytes);
        } catch (...) {
            writer.stopped = std::current_exception();
            return 0;
        }
        return writer.out ? bytes : 0;
    }

    bool extract_entry(mz_zip_archive& zip, const mz_zip_archive_file_stat& stat, const fs::path& file,
                       const std::function<void(size_t)>& report) {
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        if (!out) {
            return false;
        }
        EntryWriter writer{out, report, nullptr};
        const bool read = mz_zip_reader_extract_to_callback(&zip, stat.m_file_index, write_entry, &writer, 0) != 0;
        out.close();
        std::error_code ec;
        if (!read || !out) {
            fs::remove(file, ec);
            if (writer.stopped) {
                std::rethrow_exception(writer.stopped);
            }
            return false;
        }
        const auto age = std::chrono::system_clock::now() - std::chrono::system_clock::from_time_t(stat.m_time);
        fs::last_write_time(
            file, fs::file_time_type::clock::now() - std::chrono::duration_cast<fs::file_time_type::duration>(age), ec);
        return true;
    }

    bool is_beatmap_ballast(const fs::path& relative, const std::string& key,
                            const std::unordered_set<std::string>& named) {
        static constexpr std::string_view videos[] = {".mp4", ".avi", ".mkv",  ".mov", ".flv",
                                                      ".wmv", ".mpg", ".mpeg", ".m4v", ".webm"};
        static constexpr std::string_view sounds[] = {".wav", ".ogg", ".mp3"};
        static constexpr std::string_view pictures[] = {".jpg", ".jpeg", ".png", ".bmp", ".gif"};
        const std::string ext = lower(relative.extension().string());
        if (std::ranges::contains(videos, ext) || ext == ".osb") {
            return true;
        }
        if (named.contains(key)) {
            return false;
        }
        return std::ranges::contains(sounds, ext) ||
               (std::ranges::contains(pictures, ext) && relative.has_parent_path());
    }
} // namespace

static bool already_extracted(const fs::path& file, const mz_zip_archive_file_stat& entry) {
    struct stat info = {};
    return stat(file.string().c_str(), &info) == 0 && static_cast<mz_uint64>(info.st_size) == entry.m_uncomp_size &&
           info.st_mtime == entry.m_time;
}

void extract_osz(const fs::path& osz_path, const std::function<void(float)>& on_progress) {
    fs::path out_dir = osz_path.parent_path() / osz_path.stem();
    std::error_code ec;
    fs::create_directories(out_dir, ec);
    fs::path canonical_out_dir = fs::canonical(out_dir, ec);
    if (ec) {
        spdlog::error("extract_osz: failed to resolve {}", out_dir.string());
        return;
    }

    mz_zip_archive zip = {};
    if (!mz_zip_reader_init_file(&zip, osz_path.string().c_str(), 0)) {
        spdlog::error("extract_osz: failed to open {}", osz_path.string());
        return;
    }
    std::unique_ptr<mz_zip_archive, decltype(&mz_zip_reader_end)> zip_closer(&zip, mz_zip_reader_end);
    const auto started = std::chrono::steady_clock::now();

    const auto num_files = mz_zip_reader_get_num_files(&zip);
    bool all_ok = true;
    uint64_t total = 0, done = 0, written = 0;
    size_t files = 0;
    std::vector<mz_zip_archive_file_stat> charts, others;
    for (auto i = 0u; i < num_files; i++) {
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&zip, i, &stat)) {
            all_ok = false;
            continue;
        }
        if (mz_zip_reader_is_file_a_directory(&zip, i)) {
            continue;
        }
        total += stat.m_uncomp_size;
        (fs::path(stat.m_filename).extension() == ".osu" ? charts : others).push_back(stat);
    }

    const std::function<void(size_t)> report = [&](size_t bytes) {
        done += bytes;
        if (on_progress) {
            on_progress(total > 0 ? static_cast<float>(static_cast<double>(done) / static_cast<double>(total)) : 1.0f);
        }
    };
    const auto extract = [&](const mz_zip_archive_file_stat& stat, const std::string& suffix) -> fs::path {
        fs::path out_file;
        if (!resolve_safe_extract_path(out_dir, canonical_out_dir, stat.m_filename, out_file)) {
            spdlog::warn("extract_osz: skipping unsafe entry {}", stat.m_filename);
            all_ok = false;
            return {};
        }
        if (suffix.empty() && already_extracted(out_file, stat)) {
            report(stat.m_uncomp_size);
            return out_file;
        }
        out_file += suffix;
        if (!extract_entry(zip, stat, out_file, report)) {
            spdlog::warn("extract_osz: failed to extract {} from {}", stat.m_filename, osz_path.string());
            all_ok = false;
            return {};
        }
        written += stat.m_uncomp_size;
        files++;
        return out_file;
    };

    // The charts get their names last: a folder without them is no song yet, whatever ends the extraction.
    static constexpr const char* UNFINISHED = ".part";
    std::vector<fs::path> unfinished;
    size_t left_out = 0;
    try {
        for (const auto& stat : charts) {
            if (fs::path file = extract(stat, UNFINISHED); !file.empty()) {
                unfinished.push_back(std::move(file));
            }
        }

        const auto key = [](const fs::path& file) {
            std::string text = lower(file.generic_string());
            std::ranges::replace(text, '\\', '/');
            return fs::path(text).lexically_normal().generic_string();
        };
        const auto entry_key = [&](const mz_zip_archive_file_stat& stat) {
            return key(out_dir / utf8_from_utf8_or_sjis(stat.m_filename));
        };
        bool everything = platform_traits().unpacks_whole_beatmaps;
        std::unordered_set<std::string> named;
        if (!everything) {
            std::unordered_set<std::string> present;
            for (const auto& stat : others) {
                present.insert(entry_key(stat));
                everything |= lower(fs::path(stat.m_filename).extension().string()) == ".tja";
            }
            for (const fs::path& chart : unfinished) {
                const OsuParser parser(chart);
                named.insert(key(parser.metadata.wave));
                named.insert(key(parser.metadata.preimage));
                everything |= !present.contains(key(parser.metadata.wave));
            }
        }
        for (const auto& stat : others) {
            if (!everything && is_beatmap_ballast(stat.m_filename, entry_key(stat), named)) {
                left_out++;
                report(stat.m_uncomp_size);
                continue;
            }
            extract(stat, "");
        }
    } catch (...) {
        for (const fs::path& file : unfinished) {
            fs::remove(file, ec);
        }
        throw;
    }
    zip_closer.reset(); // an open file can be neither renamed nor removed everywhere

    for (const fs::path& file : unfinished) {
        fs::path chart = file;
        chart.replace_extension();
        fs::rename(file, chart, ec);
        if (ec) {
            spdlog::warn("extract_osz: failed to name {}: {}", chart.string(), ec.message());
            all_ok = false;
        }
    }

    const auto ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    const std::string work = std::format("{} files, {} kB in {} ms, {} left out", files, written / 1024, ms, left_out);
    if (!all_ok) {
        spdlog::warn("extract_osz: keeping {} because extraction was incomplete ({})", osz_path.string(), work);
        return;
    }
    spdlog::info("extract_osz: extracted {} to {} ({})", osz_path.string(), out_dir.string(), work);
    if (left_out > 0) {
        // The archive still holds what was left out, so it stays, under a name that is not unpacked again.
        fs::path unpacked = osz_path;
        unpacked += ".unpacked";
        fs::rename(osz_path, unpacked, ec);
        if (!ec) {
            spdlog::info("extract_osz: the archive is now {}", unpacked.string());
        }
    } else {
        fs::remove(osz_path, ec);
    }
    if (ec) {
        spdlog::warn("extract_osz: {} stays and will be unpacked again: {}", osz_path.string(), ec.message());
    }
}

void ensure_skin_extracted(const std::string& skin_name) {
    fs::path skin_dir = fs::path("Skins") / skin_name;
    fs::path marker = skin_dir / ".extracted";
    std::error_code ec;
    if (fs::exists(marker, ec)) {
        return;
    }

    fs::path zip_path = fs::path("Skins") / (skin_name + ".zip");
    if (!fs::exists(zip_path, ec)) {
        return;
    }

    mz_zip_archive zip = {};
    if (!mz_zip_reader_init_file(&zip, zip_path.string().c_str(), 0)) {
        spdlog::error("ensure_skin_extracted: failed to open {}", zip_path.string());
        return;
    }

    const auto num_files = mz_zip_reader_get_num_files(&zip);

    constexpr std::string_view finder_folder = "__MACOSX/";

    std::string common_prefix;
    bool prefix_initialized = false;
    for (auto i = 0u; i < num_files; i++) {
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&zip, i, &stat)) {
            continue;
        }
        std::string name = stat.m_filename;
        if (name.starts_with(finder_folder)) {
            continue;
        }
        auto slash = name.find('/');
        if (slash == std::string::npos) {
            common_prefix.clear();
            break;
        }
        std::string top = name.substr(0, slash + 1);
        if (!prefix_initialized) {
            common_prefix = top;
            prefix_initialized = true;
        } else if (top != common_prefix) {
            common_prefix.clear();
            break;
        }
    }

    fs::create_directories(skin_dir, ec);
    fs::path canonical_skin_dir = fs::canonical(skin_dir, ec);
    if (ec) {
        spdlog::error("ensure_skin_extracted: failed to resolve {}", skin_dir.string());
        mz_zip_reader_end(&zip);
        return;
    }
    bool write_failed = false;
    for (auto i = 0u; i < num_files; i++) {
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&zip, i, &stat)) {
            continue;
        }
        if (mz_zip_reader_is_file_a_directory(&zip, i)) {
            continue;
        }

        std::string name = stat.m_filename;
        if (!common_prefix.empty() && name.starts_with(common_prefix)) {
            name = name.substr(common_prefix.size());
        }
        if (name.empty() || name.starts_with(finder_folder)) {
            continue;
        }

        fs::path out_file;
        if (!resolve_safe_extract_path(skin_dir, canonical_skin_dir, name, out_file)) {
            spdlog::warn("ensure_skin_extracted: skipping unsafe entry {}", stat.m_filename);
            continue;
        }

        if (!mz_zip_reader_extract_to_file(&zip, i, out_file.string().c_str(), 0)) {
            const mz_zip_error error = mz_zip_get_last_error(&zip);
            write_failed |= error == MZ_ZIP_WRITE_CALLBACK_FAILED || error == MZ_ZIP_FILE_CLOSE_FAILED;
            spdlog::warn("ensure_skin_extracted: failed to extract {} from {}: {}", stat.m_filename, zip_path.string(),
                         mz_zip_get_error_string(error));
        }
    }

    mz_zip_reader_end(&zip);
    if (write_failed) {
        spdlog::error("ensure_skin_extracted: {} could not be written completely", skin_dir.string());
        return;
    }
    spdlog::info("ensure_skin_extracted: extracted {} to {}", zip_path.string(), skin_dir.string());

    std::ofstream marker_file(marker, std::ios::trunc);
    if (!marker_file) {
        spdlog::warn("ensure_skin_extracted: failed to write completion marker for {}", skin_name);
    }
}

std::vector<std::string> list_available_skins() {
    std::vector<std::string> names;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(fs::path("Skins"), ec)) {
        if (e.is_directory(ec) && fs::exists(e.path() / "Graphics", ec)) {
            names.push_back(e.path().filename().string());
        } else if (e.path().extension() == ".zip") {
            names.push_back(e.path().stem().string());
        }
    }
    std::ranges::sort(names);
    names.erase(std::ranges::unique(names).begin(), names.end());
    return names;
}

static void collect_navigation_file(const fs::path& path, std::vector<fs::path>& files) {
    auto name = path.filename().string();
    if (name.starts_with("song_list") && path.extension() == ".txt") {
        files.push_back(path);
        return;
    }
    if (name.size() != 7) {
        return;
    }
    std::ranges::transform(name, name.begin(), [](unsigned char c) { return std::tolower(c); });
    if (name == "box.def") {
        const auto definition = path.parent_path() / "box.def";
        std::error_code ec;
        if (fs::exists(definition, ec)) {
            files.push_back(definition);
        }
    }
}

#ifdef _WIN32
// Windows walk for collect_charts_from. recursive_directory_iterator stats every entry and
// fs::canonical stats every component of every folder, which took seconds on a library of a few
// thousand folders; a directory listing already carries each entry's attributes. Same paths in the
// same order as the portable walk below.
struct ChartWalk {
    std::vector<fs::path>& songs;
    std::vector<fs::path>* osz_out;
    std::vector<fs::path>& song_lists;
    const std::function<void(size_t)>& on_found;
    // Resolved path of every folder entered: a link back to one of them is not followed again.
    // A plain folder resolves to its parent's resolved path plus its name, so only links are opened.
    std::unordered_set<std::wstring> visited_dirs;

    void add(const fs::path& p, const fs::path& ext, bool under_fumen) {
        if (ext == ".tja" || ext == ".osu") {
            songs.push_back(p);
        } else if (ext == ".osz") {
            if (osz_out) {
                osz_out->push_back(p);
            }
        } else if (ext == ".bin" && under_fumen) {
            songs.push_back(p);
        }
    }

    // `entries` is the listing of `dir`; `resolved` is dir's resolved path
    void walk(const fs::path& dir, const std::wstring& resolved, const std::vector<Win32DirEntry>& entries,
              bool under_fumen) {
        for (const Win32DirEntry& e : entries) {
            fs::path p = dir / e.name;
            if (!e.is_dir) {
                collect_navigation_file(p, song_lists);
                add(p, p.extension(), under_fumen);
                if (on_found) {
                    on_found(songs.size());
                }
                continue;
            }
            std::wstring child_resolved = e.is_reparse ? win32_final_path(p) : resolved + L'\\' + e.name;
            if (child_resolved.empty()) {
                // Cannot prove this is not a loop -> do not recurse into it.
                spdlog::warn("collect_charts_from: cannot canonicalize {}, skipping recursion", p.string());
                continue;
            }
            if (!visited_dirs.insert(child_resolved).second) {
                continue;
            }

            std::vector<Win32DirEntry> children;
            const bool listed = win32_list_dir(p, children);
#ifdef SUPPORT_FUMEN
            // Both data roots have a fumen folder: only then ask them
            bool has_fumen = false;
            for (const Win32DirEntry& c : children) {
                if (c.is_dir && _wcsicmp(c.name.c_str(), L"fumen") == 0) {
                    has_fumen = true;
                    break;
                }
            }
            if (has_fumen && (gen4::find_data_root(p) == p || gen3::find_data_root(p) == p)) {
                continue;
            }
#endif
            add(p, p.extension(), under_fumen);
            if (listed) {
                walk(p, child_resolved, children, under_fumen || e.name == L"fumen");
            }
        }
    }
};
#endif

static void collect_charts_from(const fs::path& path, std::vector<fs::path>& songs, std::vector<fs::path>* osz_out,
                                std::vector<fs::path>& song_lists, const std::function<void(size_t)>& on_found) {
    std::vector<PlatformFileEntry> native_entries;
    const bool native_listed = platform_list_directory(path, native_entries);
    const auto list = [&](const fs::path& folder, std::vector<PlatformFileEntry>& entries) {
        if (on_found) {
            on_found(songs.size());
        }
        return platform_list_directory(folder, entries);
    };
    auto native_files = native_listed ? walk_native_directories(std::move(native_entries), list) : std::nullopt;
    if (native_files) {
        for (const auto& entry : *native_files) {
            if (on_found) {
                on_found(songs.size());
            }
            collect_navigation_file(entry.path, song_lists);
            const auto ext = entry.path.extension();
            if (ext == ".tja" || ext == ".osu") {
                songs.push_back(entry.path);
            } else if (ext == ".osz" && osz_out) {
                osz_out->push_back(entry.path);
            } else if (ext == ".bin") {
                for (auto parent = entry.path.parent_path(); !parent.empty() && parent != parent.parent_path();
                     parent = parent.parent_path()) {
                    if (parent.filename() == "fumen") {
                        songs.push_back(entry.path);
                        break;
                    }
                }
            }
        }
        return;
    }
    if (native_listed) {
        if (on_found) {
            on_found(songs.size());
        }
        spdlog::warn("Native chart walk failed for {}; retrying with the portable walker", path.string());
    }
#ifdef _WIN32
    std::vector<Win32DirEntry> entries;
    if (!win32_list_dir(path, entries)) {
        throw fs::filesystem_error("cannot open directory", path,
                                   std::make_error_code(std::errc::no_such_file_or_directory));
    }
    bool under_fumen = false;
    for (fs::path dir = path; !dir.empty() && dir != dir.parent_path(); dir = dir.parent_path()) {
        if (dir.filename() == "fumen") {
            under_fumen = true;
            break;
        }
    }
    ChartWalk w{songs, osz_out, song_lists, on_found, {}};
    std::wstring root = win32_final_path(path);
    if (root.empty()) {
        root = fs::absolute(path).wstring();
    }
    w.visited_dirs.insert(root);
    w.walk(path, root, entries, under_fumen);
#else
    // A symlinked directory that points back at one of its own ancestors would
    // otherwise make the recursive iterator loop forever. Track the canonical
    // path of every directory entered so a symlink resolving to one of them
    struct OpenFolder {
        fs::directory_iterator next;
        fs::path resolved;
    };
    std::unordered_set<std::string> visited_dirs;
    std::error_code canon_ec;
    fs::path root_canonical = fs::canonical(path, canon_ec);
    if (canon_ec) {
        root_canonical = fs::absolute(path);
    }
    visited_dirs.insert(root_canonical.string());
    std::error_code it_ec;
    std::vector<OpenFolder> folders;
    folders.push_back({fs::directory_iterator(path, fs::directory_options::skip_permission_denied), root_canonical});
    while (!folders.empty()) {
        auto& folder = folders.back();
        if (folder.next == fs::directory_iterator()) {
            folders.pop_back();
            continue;
        }
        const fs::directory_entry entry = *folder.next;
        folder.next.increment(it_ec);
        if (it_ec) {
            spdlog::warn("collect_charts_from: cannot read the rest of {}: {}", entry.path().parent_path().string(),
                         it_ec.message());
        }
        if (on_found) {
            on_found(songs.size());
        }

        std::error_code dir_ec;
        bool is_dir = entry.is_directory(dir_ec);
        fs::path entry_canonical;
        if (is_dir) {
            canon_ec.clear();
            entry_canonical = entry.is_symlink(dir_ec) ? fs::canonical(entry.path(), canon_ec)
                                                       : folder.resolved / entry.path().filename();
            if (canon_ec) {
                // Cannot prove this is not a loop -> do not recurse into it.
                spdlog::warn("collect_charts_from: cannot canonicalize {}, skipping recursion", entry.path().string());
                continue;
            }
            if (!visited_dirs.insert(entry_canonical.string()).second) {
                continue;
            }
        }

#ifdef SUPPORT_FUMEN
        if (is_dir && (gen4::find_data_root(entry.path()) == entry.path() ||
                       gen3::find_data_root(entry.path()) == entry.path())) {
            continue;
        }
#endif

        if (!is_dir) {
            collect_navigation_file(entry.path(), song_lists);
        }
        auto ext = entry.path().extension();
        if (ext == ".tja" || ext == ".osu") {
            songs.push_back(entry.path());
        } else if (ext == ".osz") {
            if (osz_out) {
                osz_out->push_back(entry.path());
            }
        } else if (ext == ".bin") {
            bool under_fumen = false;
            for (fs::path dir = entry.path().parent_path(); !dir.empty() && dir != dir.parent_path();
                 dir = dir.parent_path()) {
                if (dir.filename() == "fumen") {
                    under_fumen = true;
                    break;
                }
            }
            if (under_fumen) {
                songs.push_back(entry.path());
            }
        }

        if (is_dir) {
            fs::directory_iterator children(entry.path(), fs::directory_options::skip_permission_denied, it_ec);
            if (it_ec) {
                spdlog::warn("collect_charts_from: cannot open {}: {}", entry.path().string(), it_ec.message());
            } else {
                folders.push_back({std::move(children), std::move(entry_canonical)});
            }
        }
    }
#endif
}

std::vector<fs::path> get_song_files(const std::vector<fs::path>& root_path,
                                     const std::function<void(size_t)>& on_found,
                                     const std::function<void(float)>& on_unpacked) {
    platform_begin_file_scan();
    std::vector<fs::path> songs;
    std::vector<fs::path> song_lists, covered_roots;
    for (const fs::path& path : root_path) {
#ifdef SUPPORT_FUMEN
        if (!gen4::find_data_root(path).empty() || !gen3::find_data_root(path).empty()) {
            continue;
        }
#endif

        std::vector<fs::path> osz_files;
        try {
            collect_charts_from(path, songs, &osz_files, song_lists, on_found);
            covered_roots.push_back(path);
        } catch (const std::filesystem::filesystem_error& e) {
            spdlog::error("Error scanning song directory: {}", e.what());
            continue;
        }

        if (!osz_files.empty()) {
            for (size_t i = 0; i < osz_files.size(); i++) {
                extract_osz(osz_files[i], [&](float done) {
                    if (on_unpacked) {
                        on_unpacked((static_cast<float>(i) + done) / static_cast<float>(osz_files.size()));
                    }
                });
            }
            for (const auto& osz : osz_files) {
                fs::path out_dir = osz.parent_path() / osz.stem();
                std::error_code ec;
                if (!fs::exists(out_dir, ec)) {
                    continue;
                }
                try {
                    collect_charts_from(out_dir, songs, nullptr, song_lists, on_found);
                } catch (const std::filesystem::filesystem_error& e) {
                    spdlog::error("Error scanning extracted archive {}: {}", out_dir.string(), e.what());
                }
            }
        }
    }
    for (fs::path& chart : online_songs::listed_charts(root_path)) {
        songs.push_back(std::move(chart));
    }
    std::unordered_set<std::string> seen;
    std::vector<fs::path> deduped;
    deduped.reserve(songs.size());
    for (auto& p : songs) {
        if (seen.insert(p.string()).second) {
            deduped.push_back(std::move(p));
        }
    }
    auto snapshot_entries = deduped;
    snapshot_entries.insert(snapshot_entries.end(), song_lists.begin(), song_lists.end());
    auto snapshot = std::make_shared<SongFileSnapshot>(std::move(covered_roots), std::move(snapshot_entries), true);
    {
        std::scoped_lock lock(snapshot_mutex);
        song_file_snapshot = std::move(snapshot);
        navigation_files = std::move(song_lists);
    }
    return deduped;
}

// Parsed skin JSON (texture.json etc.) by path, kept across screens.
static AssetCache<rapidjson::Document>& skin_json_cache() {
    static AssetCache<rapidjson::Document> cache(asset_cache_budget(16u << 20));
    return cache;
}

rapidjson::Document read_json_file(const fs::path& file_path) {
    if (file_path.extension() != ".json") {
        throw std::runtime_error("File is not a json file: " + file_path.string());
    }

    const std::string cache_key = file_path.lexically_normal().generic_string();
    const bool cacheable =
        skin_json_cache().enabled() && (cache_key.starts_with("Skins/") || cache_key.contains("/Skins/"));
    if (cacheable) {
        if (auto cached = skin_json_cache().get(cache_key)) {
            rapidjson::Document copy;
            copy.CopyFrom(*cached, copy.GetAllocator());
            return copy;
        }
    }
    const std::vector<unsigned char> bytes = load_file_bytes(file_path.string().c_str());
    if (bytes.empty()) {
        throw std::runtime_error((fs::exists(file_path) ? "Failed to open file: " : "File not found: ") +
                                 file_path.string());
    }
    rapidjson::Document doc;
    doc.Parse(reinterpret_cast<const char*>(bytes.data()), bytes.size());

    if (doc.HasParseError()) {
        throw std::runtime_error("Failed to parse " + file_path.string() + ": " + std::to_string(doc.GetParseError()));
    }
    if (cacheable) {
        auto cached = std::make_shared<rapidjson::Document>();
        cached->CopyFrom(doc, cached->GetAllocator());
        const size_t bytes = sizeof(rapidjson::Document) + cached->GetAllocator().Capacity();
        skin_json_cache().put(cache_key, std::move(cached), bytes);
    }

    return doc;
}

void replace_file(const fs::path& from, const fs::path& to, std::error_code& ec) {
    fs::rename(from, to, ec);
    if (!ec) {
        return;
    }
    fs::path aside = to;
    aside += ".old";
    std::error_code ignored;
    fs::remove(aside, ignored);
    fs::rename(to, aside, ignored);
    fs::rename(from, to, ec);
    if (ec) {
        fs::rename(aside, to, ignored);
    } else {
        fs::remove(aside, ignored);
    }
}

bool write_json_file(const fs::path& file_path, const rapidjson::Document& doc) {
    rapidjson::StringBuffer buffer;
    rapidjson::PrettyWriter<rapidjson::StringBuffer> writer(buffer);
    writer.SetIndent(' ', 4);
    writer.SetFormatOptions(rapidjson::kFormatSingleLineArray);
    doc.Accept(writer);

    fs::path tmp_path = file_path;
    tmp_path += ".tmp";
    std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
    out << buffer.GetString() << '\n';
    out.close();
    std::error_code ec;
    if (out) {
        platform_sync_file(tmp_path);
        fs::rename(tmp_path, file_path, ec);
        if (ec) {
            fs::copy_file(tmp_path, file_path, fs::copy_options::overwrite_existing, ec);
        }
    }
    const bool written = out && !ec;
    fs::remove(tmp_path, ec);
    if (!written) {
        spdlog::error("Failed to write {}", file_path.string());
        return false;
    }
    skin_json_cache().put(file_path.lexically_normal().generic_string(), nullptr, 0);
    return true;
}

namespace {
    fs::path g_skin_graphics_path;
    std::vector<fs::path> g_skin_chain; // Graphics paths: the skin, its parent, the parent's parent ...
    std::mutex g_skin_path_mutex;

    fs::path skin_root(const fs::path& graphics_path) {
        return graphics_path.parent_path();
    }
} // namespace

fs::path resolve_parent_graphics_path(const fs::path& graphics_path) {
    rapidjson::Document skin_config_file;
    try {
        skin_config_file = read_json_file(graphics_path / "skin_config.json");
    } catch (const std::exception& e) {
        spdlog::warn("resolve_parent_graphics_path: {}", e.what());
        return graphics_path;
    }
    if (skin_config_file.IsObject() && skin_config_file.HasMember("screen") && skin_config_file["screen"].IsObject() &&
        skin_config_file["screen"].HasMember("parent") && skin_config_file["screen"]["parent"].IsString()) {
        std::string parent = skin_config_file["screen"]["parent"].GetString();
        fs::path skins_root("Skins");
        fs::path candidate = (skins_root / parent).lexically_normal();
        fs::path rel = candidate.lexically_relative(skins_root);
        if (rel.empty() || *rel.begin() == "..") {
            spdlog::warn("resolve_parent_graphics_path: rejecting unsafe parent skin path '{}'", parent);
            return graphics_path;
        }
        ensure_skin_extracted(parent);
        return candidate / "Graphics";
    }
    return graphics_path;
}

std::vector<fs::path> resolve_skin_chain(const fs::path& graphics_path) {
    std::vector<fs::path> chain{graphics_path};
    for (int depth = 0; depth < 8; depth++) {
        fs::path parent = resolve_parent_graphics_path(chain.back());
        if (parent == chain.back()) {
            break;
        }
        if (std::ranges::contains(chain, parent)) {
            spdlog::warn("resolve_skin_chain: parent cycle at '{}'", parent.string());
            break;
        }
        chain.push_back(parent);
    }
    return chain;
}

void set_skin_graphics_path(const fs::path& graphics_path) {
    std::vector<fs::path> chain = resolve_skin_chain(graphics_path);
    std::scoped_lock lock(g_skin_path_mutex);
    g_skin_graphics_path = graphics_path;
    g_skin_chain = std::move(chain);
}

std::vector<fs::path> skin_ancestor_roots() {
    std::scoped_lock lock(g_skin_path_mutex);
    std::vector<fs::path> roots;
    for (size_t i = 1; i < g_skin_chain.size(); i++) {
        roots.push_back(skin_root(g_skin_chain[i]));
    }
    return roots;
}

fs::path resolve_skin_path(const fs::path& relative_path) {
    if (relative_path.is_absolute()) {
        return {};
    }
    for (const auto& part : relative_path) {
        if (part == "..") {
            return {};
        }
    }
    fs::path child_root;
    std::vector<fs::path> chain;
    {
        std::scoped_lock lock(g_skin_path_mutex);
        child_root = skin_root(g_skin_graphics_path);
        chain = g_skin_chain;
    }
    fs::path child = child_root / relative_path;
    if (fs::exists(child)) {
        return child;
    }
    for (size_t i = 1; i < chain.size(); i++) {
        fs::path ancestor = skin_root(chain[i]) / relative_path;
        if (fs::exists(ancestor)) {
            return ancestor;
        }
    }
    return child;
}
