#include "online_songs.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <mutex>
#include <rapidjson/document.h>
#include <spdlog/spdlog.h>
#include <sstream>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "../../platform/platform.h"
#include "../file/filesystem.h"
#include "../notify.h"
#include "http.h"
#include "miniz.h" // IWYU pragma: keep

#ifdef GetObject
#undef GetObject
#endif

namespace fs = std::filesystem;

namespace online_songs {

    static constexpr std::string_view MIRRORS = "cache/songs/";

    bool is_mirrored(std::string_view path) {
        return path.starts_with(MIRRORS);
    }

    bool is_manifest_url(const std::string& entry) {
        return entry.starts_with("http://") || entry.starts_with("https://");
    }

    fs::path mirror_dir(const std::string& url) {
        std::string host = url.substr(url.find("://") + 3);
        host = host.substr(0, host.find_first_of("/?#"));
        std::ranges::replace(host, ':', '_');
        return fs::path(MIRRORS) / host;
    }

    namespace {

        struct Mirror {
            fs::path dir;
            std::string title;
            std::string files_url;
            std::unordered_map<std::string, std::string> files;
            std::unordered_map<std::string, std::array<std::string, 5>> hashes;
            std::unordered_map<std::string, std::string> local;
        };

        struct ListedCharts {
            struct Chart {
                size_t offset;
                size_t size;
                int64_t version;
            };
            std::string prefix;
            std::unordered_map<std::string, Chart> charts;
            std::vector<fs::path> folder_files;
            std::mutex mutex;
            std::unordered_set<std::string> downloaded;
            std::ifstream file;
        };

        struct Listings {
            std::mutex mutex;
            std::vector<std::shared_ptr<ListedCharts>> all;
        };

        Listings& listings() {
            static Listings l;
            return l;
        }

        std::pair<std::shared_ptr<ListedCharts>, std::string> find_listing(std::string_view path) {
            if (!is_mirrored(path)) {
                return {};
            }
            Listings& l = listings();
            std::scoped_lock lock(l.mutex);
            for (const auto& listing : l.all) {
                if (path.starts_with(listing->prefix)) {
                    return {listing, std::string(path.substr(listing->prefix.size()))};
                }
            }
            return {};
        }

        std::string utf8(const fs::path& path) {
            const auto u8 = path.generic_u8string();
            return {u8.begin(), u8.end()};
        }

        struct State {
            std::mutex mutex;
            std::vector<std::unique_ptr<Mirror>> mirrors;
        };

        State& state() {
            static State s;
            return s;
        }

        fs::path utf8_path(const std::string& s) {
            return fs::path(std::u8string(s.begin(), s.end()));
        }

        using http::url_encode;

        bool safe_relative(const std::string& rel) {
            const fs::path p = utf8_path(rel).lexically_normal();
            return !rel.empty() && !p.has_root_path() && *p.begin() != ".." && !p.filename().string().starts_with('.');
        }

        bool write_file(const fs::path& target, std::string_view body) {
            std::error_code ec;
            fs::create_directories(target.parent_path(), ec);
            fs::path tmp = target;
            tmp += ".part";
            {
                std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
                out << body;
                out.close();
                if (!out) {
                    fs::remove(tmp, ec);
                    return false;
                }
            }
            replace_file(tmp, target, ec);
            return !ec;
        }

        bool download(const std::string& url, const fs::path& target, const std::stop_token& stop = {}) {
            std::error_code ec;
            fs::create_directories(target.parent_path(), ec);
            fs::path tmp = target;
            tmp += ".part";
            bool ok = false;
            {
                std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
                if (out) {
                    ok = http::download(url, out, stop);
                    out.close();
                    ok = ok && out;
                }
            }
            if (ok) {
                replace_file(tmp, target, ec);
                ok = !ec;
            }
            if (!ok) {
                fs::remove(tmp, ec);
                if (!stop.stop_requested()) {
                    spdlog::warn("Online songs: could not download {}", url);
                }
            }
            return ok;
        }

        std::string read_file(const fs::path& path) {
            std::ifstream in(path, std::ios::binary);
            return {std::istreambuf_iterator<char>(in), {}};
        }

        void load_downloaded(Mirror& m) {
            std::ifstream in(m.dir / ".downloaded");
            std::string line;
            while (std::getline(in, line) && !in.eof()) {
                const size_t space = line.find(' ');
                if (space != std::string::npos) {
                    m.local[line.substr(space + 1)] = line.substr(0, space);
                }
            }
        }

        void save_downloaded(const Mirror& m) {
            std::string body;
            for (const auto& [rel, blob] : m.local) {
                body.append(blob).append(1, ' ').append(rel).append(1, '\n');
            }
            write_file(m.dir / ".downloaded", body);
        }

        bool on_disk(const Mirror& m, const std::string& rel) {
            std::error_code ec;
            return fs::exists(m.dir / utf8_path(rel), ec);
        }

        bool has_current(const Mirror& m, const std::string& rel, const std::string& blob) {
            auto it = m.local.find(rel);
            return it != m.local.end() && it->second == blob && on_disk(m, rel);
        }

        template<typename OnDone>
        bool fetch_files(Mirror& m, const std::vector<std::pair<std::string, std::string>>& jobs, OnDone on_done,
                         const std::stop_token& stop = {}) {
            std::mutex result_mutex;
            std::atomic<size_t> next{0};
            std::atomic<bool> complete{true};
            if (!jobs.empty()) {
                save_downloaded(m);
            }
            std::ofstream finished(m.dir / ".downloaded", std::ios::binary | std::ios::app);
            auto worker = [&] {
                for (size_t i = next++; i < jobs.size() && !stop.stop_requested(); i = next++) {
                    const auto& [rel, blob] = jobs[i];
                    if (download(m.files_url + url_encode(rel), m.dir / utf8_path(rel), stop)) {
                        std::scoped_lock lock(result_mutex);
                        m.local[rel] = blob;
                        if (const auto [listing, chart] = find_listing(utf8(m.dir / utf8_path(rel))); listing) {
                            std::scoped_lock listing_lock(listing->mutex);
                            listing->downloaded.insert(chart);
                        }
                        finished << blob << ' ' << rel << std::endl;
                    } else {
                        complete = false;
                    }
                    on_done();
                }
            };
            if (const size_t at_once = platform_download_connections(); at_once == 1) {
                worker();
            } else {
                std::vector<std::jthread> pool;
                try {
                    for (size_t i = 0; i < std::min(at_once, jobs.size()); i++) {
                        pool.emplace_back(worker);
                    }
                } catch (const std::system_error& e) {
                    spdlog::warn("Online songs: only {} threads started: {}", pool.size(), e.what());
                    if (pool.empty()) {
                        worker();
                    }
                }
            }
            finished.close();
            save_downloaded(m);
            return complete;
        }

        // the mirror holding `chart` and the chart's path inside it
        std::pair<Mirror*, std::string> find_chart(const fs::path& chart) {
            const fs::path abs = fs::absolute(chart).lexically_normal();
            for (const auto& m : state().mirrors) {
                const fs::path rel = abs.lexically_relative(fs::absolute(m->dir).lexically_normal());
                if (!rel.empty() && *rel.begin() != "..") {
                    const auto u8 = rel.generic_u8string();
                    return {m.get(), std::string(u8.begin(), u8.end())};
                }
            }
            return {nullptr, {}};
        }

        int64_t version_of(const std::string& blob) {
            return std::strtoll(blob.substr(0, 15).c_str(), nullptr, 16);
        }

        void sync_one(const std::string& url, const fs::path& dir, std::atomic<float>& progress) {
            rapidjson::Document cached;
            const std::string cached_text = read_file(dir / ".manifest");
            cached.Parse(cached_text.c_str());
            const bool have_cached = !cached.HasParseError() && cached.IsObject() && cached.HasMember("files");

            const std::string since =
                have_cached && cached["version"].IsString() ? url_encode(cached["version"].GetString()) : "";
            const http::Response r =
                http::get(url + (url.contains('?') ? "&" : "?") + "since=" + since, 120000, have_cached ? 15 : 0);

            rapidjson::Document fresh;
            if (r.status == 200) {
                fresh.Parse(r.body.c_str());
            }
            const bool got_full = !fresh.HasParseError() && fresh.IsObject() && fresh.HasMember("files");
            if (got_full) {
                std::error_code ec;
                fs::remove(dir / ".charts", ec); // first: it belongs to the manifest before
                write_file(dir / ".manifest", r.body);
            } else if (!have_cached) {
                spdlog::warn("Online songs: no manifest for {} (HTTP {})", url, r.status);
                return;
            } else if (!fresh.IsObject() || !fresh.HasMember("version")) {
                spdlog::warn("Online songs: could not fetch {} (HTTP {}), using the last copy", url, r.status);
            }
            const rapidjson::Document& doc = got_full ? fresh : cached;
            if (!doc["commit"].IsString() || !doc["repo"].IsString() || !doc["files"].IsObject() ||
                !doc["stubs"].IsObject() || !doc["hashes"].IsObject()) {
                spdlog::warn("Online songs: malformed manifest for {}", url);
                return;
            }

            auto m = std::make_unique<Mirror>();
            m->dir = dir;
            if (doc.HasMember("title") && doc["title"].IsString()) {
                m->title = doc["title"].GetString();
            }
            m->files_url = std::string(doc["repo"].GetString()) + "/media/commit/" + doc["commit"].GetString() + "/";
            for (const auto& f : doc["files"].GetObject()) {
                if (f.value.IsString() && safe_relative(f.name.GetString())) {
                    m->files.emplace(f.name.GetString(), f.value.GetString());
                }
            }
            for (const auto& h : doc["hashes"].GetObject()) {
                if (h.value.IsArray() && h.value.Size() == 5) {
                    auto& hashes = m->hashes[h.name.GetString()];
                    for (rapidjson::SizeType i = 0; i < 5; i++) {
                        hashes[i] = h.value[i].IsString() ? h.value[i].GetString() : "";
                    }
                }
            }
            load_downloaded(*m);

            int removed = 0;
            for (auto it = m->local.begin(); it != m->local.end();) {
                auto listed = m->files.find(it->first);
                std::string_view blob = it->second;
                if (blob.starts_with('~')) {
                    blob.remove_prefix(1);
                }
                if (listed != m->files.end() && listed->second == blob) {
                    ++it;
                    continue;
                }
                std::error_code ec;
                fs::remove(dir / utf8_path(it->first), ec);
                it = m->local.erase(it);
                removed++;
            }

            std::shared_ptr<ListedCharts> listed;
            std::string descriptions;
            size_t described = 0;
            if (platform_traits().keeps_online_charts_together) {
                listed = std::make_shared<ListedCharts>();
                listed->prefix = utf8(dir) + "/";
                for (const auto& [rel, blob] : m->local) {
                    listed->downloaded.insert(rel);
                }
            }

            int stubs = 0;
            for (const auto& s : doc["stubs"].GetObject()) {
                const std::string rel = s.name.GetString();
                auto blob = m->files.find(rel);
                if (blob == m->files.end() || !s.value.IsString()) {
                    continue;
                }
                // a box.def comes whole; a chart is a stub until fetch_song brings the real one
                const bool chart = utf8_path(rel).extension() == ".tja" && m->hashes.contains(rel);
                if (listed && chart) {
                    const size_t size = s.value.GetStringLength();
                    listed->charts.emplace(rel, ListedCharts::Chart{described, size, version_of(blob->second)});
                    descriptions.append(s.value.GetString(), size);
                    described += size;
                    continue;
                }
                if (listed) {
                    listed->folder_files.push_back(dir / utf8_path(rel));
                }
                const std::string marker = chart ? "~" + blob->second : blob->second;
                auto have = m->local.find(rel);
                if (have != m->local.end() && (have->second == marker || have->second == blob->second) &&
                    on_disk(*m, rel)) {
                    continue;
                }
                if (write_file(dir / utf8_path(rel), {s.value.GetString(), s.value.GetStringLength()})) {
                    m->local[rel] = marker;
                    stubs++;
                }
            }

            if (listed) {
                std::error_code ec;
                if (fs::file_size(dir / ".charts", ec) != described || ec) {
                    write_file(dir / ".charts", descriptions);
                    stubs += static_cast<int>(listed->charts.size());
                }
                descriptions = {};
                listed->file.open(dir / ".charts", std::ios::binary);
            }

            // charts the server sent no stub for are fetched whole so song select still lists them
            std::vector<std::pair<std::string, std::string>> jobs;
            for (const auto& [rel, blob] : m->files) {
                const fs::path ext = utf8_path(rel).extension();
                if ((ext == ".tja" || ext == ".def") && !m->local.contains(rel) &&
                    !(listed && listed->charts.contains(rel))) {
                    jobs.emplace_back(rel, blob);
                }
            }
            std::atomic<size_t> done{0};
            fetch_files(*m, jobs, [&] { progress = static_cast<float>(++done) / jobs.size(); });
            spdlog::info("Online songs ({}): {} files listed, {} stubs written, {} downloaded, {} removed", url,
                         m->files.size(), stubs, jobs.size(), removed);
            if (listed) { // both or neither: a listing alone shows songs that cannot be fetched
                std::scoped_lock lock(listings().mutex);
                listings().all.push_back(std::move(listed));
            }
            state().mirrors.push_back(std::move(m));
        }

    } // namespace

    void sync(const Manifests& manifests, std::atomic<float>& progress) {
        std::scoped_lock lock(state().mutex);
        for (const auto& [url, dir] : manifests) {
            if (std::ranges::contains(state().mirrors, dir, &Mirror::dir)) {
                continue;
            }
            progress = 0.0f;
            try {
                sync_one(url, dir, progress);
            } catch (const std::exception& e) {
                spdlog::error("Online songs ({}): {}", url, e.what());
            }
        }
    }

    std::optional<std::array<std::string, 5>> chart_hashes(const fs::path& chart) {
        std::scoped_lock lock(state().mutex);
        auto [m, rel] = find_chart(chart);
        if (!m) {
            return std::nullopt;
        }
        auto it = m->hashes.find(rel);
        return it != m->hashes.end() ? std::optional(it->second) : std::nullopt;
    }

    std::vector<fs::path> listed_charts(const std::vector<fs::path>& roots) {
        std::vector<fs::path> charts;
        std::scoped_lock lock(listings().mutex);
        for (const auto& listing : listings().all) {
            if (std::ranges::any_of(roots, [&](const fs::path& root) { return utf8(root) + "/" == listing->prefix; })) {
                for (const auto& [rel, chart] : listing->charts) {
                    charts.push_back(utf8_path(listing->prefix + rel));
                }
            }
        }
        return charts;
    }

    std::vector<fs::path> listed_folder_files(const std::vector<fs::path>& roots) {
        std::vector<fs::path> files;
        std::scoped_lock lock(listings().mutex);
        for (const auto& listing : listings().all) {
            if (std::ranges::any_of(roots, [&](const fs::path& root) { return utf8(root) + "/" == listing->prefix; })) {
                files.insert(files.end(), listing->folder_files.begin(), listing->folder_files.end());
            }
        }
        return files;
    }

    std::optional<int64_t> listed_version(const fs::path& chart) {
        const auto [listing, rel] = find_listing(utf8(chart));
        if (!listing) {
            return std::nullopt;
        }
        const auto it = listing->charts.find(rel);
        return it != listing->charts.end() ? std::optional(it->second.version) : std::nullopt;
    }

    bool needs_download(const fs::path& chart) {
        const auto [listing, rel] = find_listing(utf8(chart));
        if (!listing || !listing->charts.contains(rel)) {
            return false;
        }
        std::scoped_lock lock(listing->mutex);
        return !listing->downloaded.contains(rel);
    }

    bool read_listed_chart(std::string_view path, std::vector<unsigned char>& out) {
        const auto [listing, rel] = find_listing(path);
        if (!listing) {
            return false;
        }
        const auto it = listing->charts.find(rel);
        std::scoped_lock lock(listing->mutex);
        std::error_code ec;
        if (it == listing->charts.end() ||
            (listing->downloaded.contains(rel) && fs::exists(utf8_path(std::string(path)), ec))) {
            return false;
        }
        out.resize(it->second.size);
        listing->file.clear();
        listing->file.seekg(static_cast<std::streamoff>(it->second.offset));
        listing->file.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size()));
        return static_cast<size_t>(listing->file.gcount()) == out.size();
    }

    bool fetch_song(const fs::path& chart, const std::stop_token& stop) {
        std::scoped_lock lock(state().mutex);
        if (stop.stop_requested()) {
            return false;
        }
        auto [m, chart_rel] = find_chart(chart);
        if (!m) {
            return true;
        }
        const size_t slash = chart_rel.rfind('/');
        const std::string prefix = slash == std::string::npos ? "" : chart_rel.substr(0, slash + 1);
        std::vector<std::pair<std::string, std::string>> jobs;
        for (const auto& [rel, blob] : m->files) {
            if (rel.starts_with(prefix) && rel.find('/', prefix.size()) == std::string::npos &&
                !has_current(*m, rel, blob)) {
                jobs.emplace_back(rel, blob);
            }
        }
        if (jobs.empty()) {
            return true;
        }
        spdlog::info("Online songs: downloading {} file(s) for {}", jobs.size(), chart.string());
        notify("Downloading song");
        return fetch_files(*m, jobs, [] {}, stop) && !stop.stop_requested();
    }

    std::string title(const fs::path& mirror) {
        std::scoped_lock lock(state().mutex);
        const auto it = std::ranges::find(state().mirrors, mirror, &Mirror::dir);
        return it != state().mirrors.end() ? (*it)->title : std::string();
    }

    bool fetch_all(const std::string& url, const fs::path& mirror, Progress& progress, const std::stop_token& stop) {
        std::atomic<float> sync_progress{0.0f};
        sync({{url, mirror}}, sync_progress);
        std::scoped_lock lock(state().mutex);
        const auto it = std::ranges::find(state().mirrors, mirror, &Mirror::dir);
        if (it == state().mirrors.end()) {
            return false;
        }
        Mirror& m = **it;
        std::vector<std::pair<std::string, std::string>> jobs;
        for (const auto& [rel, blob] : m.files) {
            if (!has_current(m, rel, blob)) {
                jobs.emplace_back(rel, blob);
            }
        }
        progress.done = 0;
        progress.total = jobs.size();
        spdlog::info("Online songs ({}): downloading {} file(s)", url, jobs.size());
        const bool complete = fetch_files(m, jobs, [&] { ++progress.done; }, stop);
        return complete && !stop.stop_requested();
    }

    std::string install_archive(const std::string& url, const fs::path& target, const std::stop_token& stop) {
        std::error_code ec;
        fs::path archive = target;
        archive += ".zip";
        if (!download(url, archive, stop)) {
            return stop.stop_requested() ? "Download cancelled" : "Could not download " + url;
        }

        fs::path staging = target;
        staging += ".part";
        fs::remove_all(staging, ec);
        mz_zip_archive zip = {};
        std::string error;
        if (!mz_zip_reader_init_file(&zip, archive.string().c_str(), 0)) {
            error = "The download is not a zip archive";
        }
        const mz_uint count = error.empty() ? mz_zip_reader_get_num_files(&zip) : 0;
        size_t extracted = 0;
        for (mz_uint i = 0; i < count && error.empty(); i++) {
            mz_zip_archive_file_stat st;
            if (!mz_zip_reader_file_stat(&zip, i, &st) || st.m_is_directory) {
                continue;
            }
            const std::string name = st.m_filename;
            const size_t top = name.find('/');
            const std::string rel = top == std::string::npos ? std::string() : name.substr(top + 1);
            if (!safe_relative(rel)) {
                continue;
            }
            size_t size = 0;
            void* data = mz_zip_reader_extract_to_heap(&zip, i, &size, 0);
            if (!data || !write_file(staging / utf8_path(rel), {static_cast<const char*>(data), size})) {
                error = "Could not extract " + rel;
            }
            mz_free(data);
            extracted++;
        }
        mz_zip_reader_end(&zip); // a no-op when init failed
        fs::remove(archive, ec);
        if (error.empty() && stop.stop_requested()) {
            error = "Download cancelled";
        }
        if (error.empty() && extracted == 0) {
            error = "The archive holds no songs";
        }
        if (!error.empty()) {
            fs::remove_all(staging, ec);
            return error;
        }
        fs::path old = target;
        old += ".old";
        fs::remove_all(old, ec);
        const bool existed = fs::exists(target, ec);
        if (existed) {
            fs::rename(target, old, ec);
        }
        if (!ec) {
            fs::rename(staging, target, ec);
            if (ec && existed) {
                std::error_code undo;
                fs::rename(old, target, undo);
            }
        }
        const std::string failure = ec ? "Could not replace " + target.string() + ": " + ec.message() : std::string();
        fs::remove_all(ec ? staging : old, ec);
        return failure;
    }

} // namespace online_songs
