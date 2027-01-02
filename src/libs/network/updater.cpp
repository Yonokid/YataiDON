#include "updater.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <memory>
#include <spdlog/spdlog.h>
#include <sstream>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../file/filesystem.h"
#include "../math/sha256.h"
#include "../notify.h"
#include "android_ca.h"
#include "http.h"

#if defined(YATAIDON_HAS_HTTP)

#include <cpr/cpr.h>

#include "../../platform/platform.h"
#include "../../platform/platform_windows.h"
#include "miniz.h" // IWYU pragma: keep

#if defined(__ANDROID__)
#include <curl/curl.h>
#include <jni.h>

#include "../gfx/sdl_compat.h"
#endif

namespace fs = std::filesystem;

namespace {

    std::string strip_dot_git(std::string url) {
        if (url.size() >= 4 && url.ends_with(".git")) {
            url.resize(url.size() - 4);
        }
        return url;
    }

    void trim(std::string& s) {
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
            s.pop_back();
        }
    }

    void init_session(cpr::Session& session) {
#if defined(__ANDROID__)
        session.SetOption(android_ca());
        curl_easy_setopt(session.GetCurlHolder()->handle, CURLOPT_SSL_EC_CURVES, "X25519:P-256:P-384");
#else
        (void)session;
#endif
    }

    const cpr::LowSpeed kStalled{100, 30};

    cpr::ProgressCallback stop_when(const std::atomic<bool>& stop) {
        return cpr::ProgressCallback{[&stop](auto, auto, auto, auto, intptr_t) { return !stop.load(); }};
    }

    cpr::Response get_url(cpr::Session& session, const std::string& url, int32_t timeout_ms, int32_t connect_timeout_ms,
                          const std::atomic<bool>& stop, const std::string& etag = {}) {
        session.SetUrl(cpr::Url{url});
        session.SetTimeout(cpr::Timeout{timeout_ms});
        session.SetConnectTimeout(cpr::ConnectTimeout{connect_timeout_ms});
        session.SetLowSpeed(kStalled);
        session.SetProgressCallback(stop_when(stop));
        session.SetHeader(etag.empty() ? cpr::Header{} : cpr::Header{{"If-None-Match", etag}});
        return session.Get();
    }

    struct ManifestEntry {
        std::string hash, path;
    };

    std::vector<ManifestEntry> parse_manifest(const std::string& text) {
        std::vector<ManifestEntry> entries;
        std::istringstream lines(text);
        std::string line;
        while (std::getline(lines, line)) {
            trim(line);
            if (line.empty()) {
                continue;
            }
            constexpr size_t kHashLength = 64;
            if (line.find_first_not_of("0123456789abcdef") != kHashLength || line[kHashLength] != ' ') {
                return {};
            }
            std::string path = line.substr(kHashLength + 1);
            if (path.starts_with(' ') || path.starts_with('*')) {
                path.erase(0, 1);
            }
            if (path.empty()) {
                return {};
            }
            entries.push_back({line.substr(0, kHashLength), std::move(path)});
        }
        return entries;
    }

    // Hashes the file in pieces rather than reading all of it into memory. Empty on a read error.
    std::string sha256_file(const fs::path& path) {
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            return {};
        }
        crypto::Sha256 ctx;
        std::vector<char> buf(1 << 20);
        while (in) {
            in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
            const std::streamsize got = in.gcount();
            if (got > 0) {
                ctx.update(reinterpret_cast<const uint8_t*>(buf.data()), static_cast<size_t>(got));
            }
        }
        if (in.bad()) {
            return {};
        }
        return crypto::to_hex(ctx.finalize());
    }

    // The hash of each skin file as of its last check, so a pass reads only the files whose size or
    // modification time changed since. Kept in cache/skin_hashes/<skin>.txt, one
    // "<hash> <size> <mtime> <path>" line per file (the path last: it may contain spaces).
    struct HashCacheEntry {
        std::string hash;
        uintmax_t size = 0;
        int64_t mtime = 0;
    };
    using HashCache = std::unordered_map<std::string, HashCacheEntry>;

    HashCache load_hash_cache(const fs::path& file) {
        HashCache cache;
        std::ifstream in(file);
        std::string line;
        while (std::getline(in, line)) {
            std::istringstream fields(line);
            HashCacheEntry e;
            if (!(fields >> e.hash >> e.size >> e.mtime)) {
                continue;
            }
            std::string rel;
            std::getline(fields >> std::ws, rel);
            if (!rel.empty()) {
                cache[rel] = std::move(e);
            }
        }
        return cache;
    }

    void save_hash_cache(const fs::path& file, const HashCache& cache) {
        const fs::path tmp = fs::path(file).concat(".tmp");
        std::error_code ec;
        fs::create_directories(file.parent_path(), ec);
        {
            std::ofstream out(tmp, std::ios::trunc);
            if (!out) {
                return;
            }
            for (const auto& [rel, e] : cache) {
                out << e.hash << ' ' << e.size << ' ' << e.mtime << ' ' << rel << '\n';
            }
            if (!out) {
                return;
            }
        }
        replace_file(tmp, file, ec);
        if (ec) {
            fs::remove(tmp, ec);
        }
    }

    // Size and modification time of `path`; false if it cannot be read
    bool file_stamp(const fs::path& path, uintmax_t& size, int64_t& mtime) {
        std::error_code ec;
        size = fs::file_size(path, ec);
        if (ec) {
            return false;
        }
        const auto t = fs::last_write_time(path, ec);
        if (ec) {
            return false;
        }
        mtime = static_cast<int64_t>(t.time_since_epoch().count());
        return true;
    }

    // HTTP 200 alone is not enough: a transfer cut short by the timeout still carries the 200 it
    // started with, and its body is only the part that arrived.
    bool fetched(const cpr::Response& r) {
        return r.status_code == 200 && r.error.code == cpr::ErrorCode::OK;
    }

    // reused across skins and threads, so each server pays one TLS handshake
    std::mutex pool_mutex;
    std::vector<std::unique_ptr<cpr::Session>> pool;

    // end of a pass: closes the connections
    void clear_session_pool() {
        std::scoped_lock lock(pool_mutex);
        pool.clear();
    }

    // a session from the pool, returned to it on destruction
    struct PooledSession {
        std::unique_ptr<cpr::Session> session;

        PooledSession() {
            {
                std::scoped_lock lock(pool_mutex);
                if (!pool.empty()) {
                    session = std::move(pool.back());
                    pool.pop_back();
                    return;
                }
            }
            session = std::make_unique<cpr::Session>();
            init_session(*session);
        }
        ~PooledSession() {
            std::scoped_lock lock(pool_mutex);
            pool.push_back(std::move(session));
        }
        cpr::Session& operator*() const { return *session; }
    };

    // downloads land here before replacing the target; cleared at the start of each pass
    constexpr const char* kSkinTempDir = ".skin-update-tmp";

    bool download_file(const std::string& url, const fs::path& target, const std::atomic<bool>& stop) {
        std::error_code ec;
        fs::create_directories(target.parent_path(), ec);
        std::ofstream out(target, std::ios::binary | std::ios::trunc);
        if (!out) {
            return false;
        }
        cpr::Session session;
        init_session(session);
        session.SetUrl(cpr::Url{url});
        session.SetTimeout(cpr::Timeout{0});
        session.SetConnectTimeout(cpr::ConnectTimeout{5000});
        session.SetLowSpeed(kStalled);
        session.SetProgressCallback(stop_when(stop));
        const cpr::Response r = session.Download(out);
        out.close();
        return fetched(r) && static_cast<bool>(out);
    }

    bool extract_entry(mz_zip_archive& zip, const std::string& name, const fs::path& target) {
        std::error_code ec;
        fs::create_directories(target.parent_path(), ec);
        const int index = mz_zip_reader_locate_file(&zip, name.c_str(), nullptr, 0);
        return index >= 0 && mz_zip_reader_extract_to_file(&zip, index, target.string().c_str(), 0);
    }

    struct Staged {
        fs::path from, to;
    };

    // Windows refuses to overwrite or delete a running exe or loaded DLL, but lets it be renamed: each
    // old file is moved into `aside` before the new one takes its name. Undone if any move fails.
    // ponytail: killed mid-swap leaves a mixed install; the window is a few renames
    bool swap_in(const std::vector<Staged>& files, const fs::path& aside) {
        std::error_code ec;
        size_t done = 0;
        for (; done < files.size(); done++) {
            const fs::path& to = files[done].to;
            fs::create_directories(to.parent_path(), ec);
            fs::create_directories((aside / to).parent_path(), ec);
            const bool existed = fs::exists(to, ec);
            if (existed) {
                fs::rename(to, aside / to, ec);
                if (ec) {
                    break;
                }
            }
            fs::rename(files[done].from, to, ec);
            if (ec) {
                std::error_code undo;
                if (existed) {
                    fs::rename(aside / to, to, undo);
                }
                break;
            }
        }
        if (done == files.size()) {
            return true;
        }
        spdlog::error("Update: could not replace {}: {}", files[done].to.string(), ec.message());
        while (done-- > 0) {
            std::error_code undo;
            fs::remove(files[done].to, undo);
            fs::rename(aside / files[done].to, files[done].to, undo);
        }
        return false;
    }

#if defined(__ANDROID__) && defined(NETWORK_ENABLED)
    void install_apk(const std::string& path) {
        JNIEnv* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
        jobject activity = static_cast<jobject>(SDL_GetAndroidActivity());
        if (!env || !activity) {
            spdlog::error("Update: could not get JNI env/activity");
            return;
        }
        jclass clazz = env->GetObjectClass(activity);
        jmethodID mid = env->GetMethodID(clazz, "installApk", "(Ljava/lang/String;)V");
        if (!mid) {
            spdlog::error("Update: YataiDONActivity.installApk(String) not found");
            env->ExceptionClear();
            env->DeleteLocalRef(clazz);
            env->DeleteLocalRef(activity);
            return;
        }
        jstring jpath = env->NewStringUTF(path.c_str());
        env->CallVoidMethod(activity, mid, jpath);
        env->DeleteLocalRef(jpath);
        env->DeleteLocalRef(clazz);
        env->DeleteLocalRef(activity);
    }
#endif

#define UPDATE_CHANNEL "https://github.com/yonokid/YataiDON/releases/download/updater/"

    bool write_file(const fs::path& path, const std::string& body) {
        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << body;
        out.close();
        if (!out) {
            fs::remove(path, ec);
            return false;
        }
        return true;
    }

    struct KeptManifest {
        std::string etag, text;
    };

    KeptManifest load_manifest(const fs::path& file, const std::string& url) {
        std::ifstream in(file, std::ios::binary);
        std::string check;
        KeptManifest kept;
        in >> check >> std::ws;
        std::getline(in, kept.etag);
        kept.text.assign(std::istreambuf_iterator<char>(in), {});
        return crypto::to_hex(crypto::sha256(url + kept.text)) == check ? kept : KeptManifest{};
    }

    void save_manifest(const fs::path& file, const std::string& url, const KeptManifest& kept) {
        write_file(file, crypto::to_hex(crypto::sha256(url + kept.text)) + " " + kept.etag + "\n" + kept.text);
    }

} // namespace

void Updater::set_current_skin(const std::string& name) {
    std::scoped_lock lock(status_mutex_);
    current_skin_ = name;
    current_file_.clear();
    files_done_ = 0;
    files_total_ = 0;
}

void Updater::set_current_file(const std::string& file) {
    std::scoped_lock lock(status_mutex_);
    current_file_ = file;
}

void Updater::set_files_total(int total) {
    std::scoped_lock lock(status_mutex_);
    files_total_ = total;
}

void Updater::note_file_done(bool updated) {
    std::scoped_lock lock(status_mutex_);
    ++files_done_;
    files_updated_ += updated;
}

bool Updater::update(const Target& target) {
    set_current_skin(target.name);
    std::error_code tmp_ec;
    fs::remove_all(target.tmp, tmp_ec); // left by a pass that was cut short, or by the last game update

    PooledSession session;

    const fs::path kept_file = fs::path(target.cache).replace_extension(".manifest");
    KeptManifest kept = load_manifest(kept_file, target.manifest_url);

    // a whole manifest or nothing: files it doesn't list get removed below, so a truncated
    // one would delete everything past the cut (and the last line must be complete)
    cpr::Response checksums = get_url(*session, target.manifest_url, 60000, 5000, stop_, kept.etag);
    const bool unchanged =
        !kept.etag.empty() && checksums.status_code == 304 && checksums.error.code == cpr::ErrorCode::OK;
    if (unchanged) {
        checksums.text = std::move(kept.text);
    } else if (!fetched(checksums) || checksums.text.empty() || checksums.text.back() != '\n') {
        spdlog::warn("Update ({}): could not fetch a complete manifest (HTTP {}, curl error {}: {})", target.name,
                     checksums.status_code, static_cast<int>(checksums.error.code), checksums.error.message);
        return false;
    }
    const std::vector<ManifestEntry> manifest = parse_manifest(checksums.text);
    if (manifest.empty()) {
        spdlog::warn("Update ({}): {} is not a list of checksums", target.name, target.manifest_url);
        return false;
    }
    if (!unchanged && !checksums.header["ETag"].empty()) {
        save_manifest(kept_file, target.manifest_url, {checksums.header["ETag"], checksums.text});
    }
    bool complete = true; // false once any listed file could not be fetched or written

    HashCache cache = load_hash_cache(target.cache);
    HashCache seen; // this manifest's files: entries for files it no longer lists are dropped
    std::unordered_set<std::string> listed;
    int updated = 0;
    struct Job {
        std::string rel_path, hash;
        fs::path local_file;
        std::string key;
    };
    std::vector<Job> jobs;
    for (const auto& [hash, rel_path] : manifest) {
        if (stop_) {
            break;
        }
        if (fs::path(rel_path).filename() == "checksums.sha256") {
            continue;
        }

        fs::path local_file = (target.root / rel_path).lexically_normal();
        const fs::path local_rel = local_file.lexically_relative(target.root);
        if (fs::path(rel_path).has_root_path() || local_rel.empty() || *local_rel.begin() == ".." ||
            *local_rel.begin() == target.tmp.filename()) {
            spdlog::warn("Update ({}): skipping unsafe manifest path {}", target.name, rel_path);
            continue;
        }
        const std::string& key = rel_path; // the manifest's own spelling (UTF-8)
        listed.insert(key);
        uintmax_t size = 0;
        int64_t mtime = 0;
        if (file_stamp(local_file, size, mtime)) {
            // unchanged since its last check: the cached hash stands for the file
            auto cached = cache.find(key);
            std::string local_hash;
            if (cached != cache.end() && cached->second.size == size && cached->second.mtime == mtime) {
                local_hash = cached->second.hash;
            } else {
                local_hash = sha256_file(local_file);
            }
            if (!local_hash.empty()) {
                seen[key] = HashCacheEntry{local_hash, size, mtime};
            }
            if (local_hash == hash) {
                continue;
            }
        }

        // File is missing or differs: this pass has at least one real update.
        any_updated_.store(true);
        jobs.push_back({rel_path, hash, std::move(local_file), key});
    }

    set_files_total(static_cast<int>(jobs.size()));
    std::mutex result_mutex;
    std::atomic<size_t> next_job{0};
    std::vector<Staged> staged;

    auto stamp = [&](const Job& job) {
        uintmax_t size = 0;
        int64_t mtime = 0;
        if (file_stamp(job.local_file, size, mtime)) {
            seen[job.key] = HashCacheEntry{job.hash, size, mtime};
        } else {
            seen.erase(job.key);
        }
    };
    auto failed = [&](const Job& job, const char* what) {
        const int error = errno;
        spdlog::warn("Update ({}): could not {} {} (errno {}); keeping the local file", target.name, what, job.rel_path,
                     error);
        std::scoped_lock lock(result_mutex);
        complete = false;
        note_file_done(false);
    };
    // a verified temp file either replaces its target now or waits for the others
    auto accept = [&](const Job& job, const fs::path& tmp) {
        std::error_code ec;
        if (target.all_or_nothing) {
            std::scoped_lock lock(result_mutex);
            staged.push_back({tmp, job.local_file});
            note_file_done(false);
            return;
        }
        fs::create_directories(job.local_file.parent_path(), ec);
        replace_file(tmp, job.local_file, ec);
        if (ec) {
            fs::remove(tmp, ec);
            failed(job, "write");
            return;
        }
        {
            std::scoped_lock lock(result_mutex);
            stamp(job);
            ++updated;
        }
        note_file_done(true);
    };

    if (!target.archive_url.empty()) {
        if (!jobs.empty()) {
            const fs::path archive = target.tmp / "archive.zip";
            set_current_file(target.archive_url);
            mz_zip_archive zip = {};
            if (!download_file(target.archive_url, archive, stop_) ||
                !mz_zip_reader_init_file(&zip, archive.string().c_str(), 0)) {
                spdlog::warn("Update ({}): could not download {}", target.name, target.archive_url);
                complete = false;
            } else {
                for (size_t i = 0; i < jobs.size() && complete && !stop_; i++) {
                    const fs::path tmp = target.tmp / "new" / std::to_string(i);
                    const std::string entry = fs::path(jobs[i].rel_path).lexically_normal().generic_string();
                    if (extract_entry(zip, entry, tmp) && sha256_file(tmp) == jobs[i].hash && platform_sync_file(tmp)) {
                        accept(jobs[i], tmp);
                    } else {
                        failed(jobs[i], "extract");
                    }
                }
                mz_zip_reader_end(&zip);
            }
        }
    } else {
        constexpr int kMaxUnreachable = 32;
        std::atomic<int> unreachable{0}; // requests in a row that got no HTTP response
        auto worker = [&] {
            PooledSession job_session;
            for (size_t i = next_job.fetch_add(1); i < jobs.size() && !stop_ && unreachable < kMaxUnreachable;
                 i = next_job.fetch_add(1)) {
                const Job& job = jobs[i];
                set_current_file(job.rel_path);

                std::string body;
                bool got = false;
                for (const std::string& base : target.file_urls) {
                    if (stop_) {
                        break;
                    }
                    cpr::Response resp = get_url(*job_session, base + http::url_encode(job.rel_path), 0, 5000, stop_);
                    unreachable = resp.status_code == 0 ? unreachable + 1 : 0;

                    if (fetched(resp) && crypto::to_hex(crypto::sha256(resp.text)) == job.hash) {
                        body = std::move(resp.text);
                        got = true;
                        break;
                    }
                    spdlog::warn("Update ({}): {} from {}: HTTP {}, {} bytes, curl error {}: {}", target.name,
                                 job.rel_path, base, resp.status_code, resp.text.size(),
                                 static_cast<int>(resp.error.code), resp.error.message);
                }
                if (!got) {
                    failed(job, "download");
                    continue;
                }

                const fs::path tmp = target.tmp / (std::to_string(i) + ".tmp");
                if (!write_file(tmp, body)) {
                    failed(job, "write");
                    continue;
                }
                accept(job, tmp);
            }
        };
        std::vector<std::thread> pool;
        const size_t n = std::min(static_cast<size_t>(platform_download_connections()), jobs.size());
        pool.reserve(n);
        try {
            for (size_t i = 0; i < n; i++) {
                pool.emplace_back(worker);
            }
        } catch (const std::system_error& e) {
            spdlog::warn("Update ({}): only {} of {} threads started: {}", target.name, pool.size(), n, e.what());
            if (pool.empty()) {
                worker();
            }
        }
        for (std::thread& t : pool) {
            t.join();
        }
        if (unreachable >= kMaxUnreachable) {
            spdlog::warn("Update ({}): server unreachable, giving up", target.name);
            complete = false;
        }
    }

    if (target.all_or_nothing && !jobs.empty()) {
        // a folder of its own: another running copy of the game may still hold the previous one's files
        const fs::path aside =
            target.tmp / ("old-" + std::to_string(std::chrono::system_clock::now().time_since_epoch().count()));
        if (!complete || staged.size() != jobs.size()) {
            return false;
        }
#ifdef YATAIDON_UPDATE_BINARY
        for (const Staged& file : staged) {
            // zip extraction drops Unix permissions
            if (file.to.filename() == YATAIDON_UPDATE_BINARY) {
                std::error_code ec;
                fs::permissions(file.from, fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                                fs::perm_options::add, ec);
            }
        }
#endif
        if (!swap_in(staged, aside)) {
            return false;
        }
        for (const Job& job : jobs) {
            stamp(job);
        }
        updated = static_cast<int>(jobs.size());
    }

    int removed = 0;
    const bool may_remove = complete && !stop_;
    for (const auto& [rel, e] : cache) {
        if (listed.contains(rel)) {
            continue;
        }
        if (!may_remove) {
            seen.emplace(rel, e);
            continue;
        }
        const fs::path local_file = (target.root / rel).lexically_normal();
        const fs::path local_rel = local_file.lexically_relative(target.root);
        if (local_rel.empty() || *local_rel.begin() == "..") {
            continue;
        }
        uintmax_t size = 0;
        int64_t mtime = 0;
        if (!file_stamp(local_file, size, mtime) || size != e.size || mtime != e.mtime) {
            continue;
        }
        std::error_code ec;
        if (!fs::remove(local_file, ec)) {
            continue;
        }
        ++removed;
        for (fs::path dir = local_file.parent_path(); dir != target.root && fs::is_empty(dir, ec) && !ec;
             dir = dir.parent_path()) {
            if (!fs::remove(dir, ec)) {
                break;
            }
        }
    }
    if (removed > 0) {
        any_updated_.store(true);
    }
    if (updated > 0 || removed > 0) {
        files_changed_.store(true);
    }

    save_hash_cache(target.cache, seen);
    // fails for a running exe moved aside; the next pass removes it
    fs::remove_all(target.tmp, tmp_ec);
    spdlog::info("Update ({}): {} file(s) updated, {} removed", target.name, updated, removed);
    return complete && !stop_;
}

bool Updater::update_skin(const std::filesystem::path& skin_dir, const std::string& repo_url,
                          const std::string& branch) {
    const std::string name = skin_dir.filename().string();
    return update({.name = name,
                   .root = skin_dir,
                   .tmp = skin_dir / kSkinTempDir,
                   .cache = fs::path("cache") / "skin_hashes" / (name + ".txt"),
                   .manifest_url = repo_url + "/raw/branch/" + branch + "/checksums.sha256",
                   .file_urls = {repo_url + "/media/branch/" + branch + "/", repo_url + "/raw/branch/" + branch + "/"},
                   .archive_url = {}});
}

#if defined(__ANDROID__) && defined(NETWORK_ENABLED)
// The APK is not replaced in place: it is handed to the system installer. `update_apk.sha256` stands in
// for the installed file's hash.
void Updater::update_game() {
    const fs::path marker = "update_apk.sha256";
    const fs::path apk = fs::absolute("update.apk");
    const fs::path part = fs::absolute("update.apk.part");

    PooledSession session;
    const cpr::Response response = get_url(*session, UPDATE_CHANNEL "checksums-android.sha256", 5000, 5000, stop_);
    std::string expected;
    std::istringstream(response.text) >> expected;
    if (!fetched(response) || expected.empty()) {
        spdlog::warn("Update check: could not fetch checksums-android.sha256 (HTTP {})", response.status_code);
        return;
    }
    std::string installed;
    if (std::ifstream in(marker); in) {
        std::getline(in, installed);
    }
    if (installed == expected) {
        spdlog::info("Update check: APK up to date");
        return;
    }

    notify("Update available, downloading");
    std::error_code ec;
    if (!download_file(UPDATE_CHANNEL "YataiDON-Android-Update.apk", part, stop_) || sha256_file(part) != expected) {
        spdlog::error("Update: APK download failed or sha256 mismatch, discarding");
        fs::remove(part, ec);
        return;
    }
    fs::rename(part, apk, ec);
    if (ec) {
        spdlog::error("Update: failed to move {} to {}: {}", part.string(), apk.string(), ec.message());
        return;
    }
    std::ofstream(marker, std::ios::trunc) << expected;
    install_apk(apk.string());
}
#elif defined(YATAIDON_UPDATE_CHECKSUMS)
void Updater::update_game() {
    // root is the working directory (the exe's folder), kept relative so a non-ASCII install path never
    // goes through a narrow string
    std::string archive = YATAIDON_UPDATE_CHECKSUMS; // checksums-<os>.sha256
    archive = "update-" + archive.substr(10, archive.size() - 17) + ".zip";
    std::error_code ec;
    for (const char* retired : {"update.sh", "update.ps1", "update.bat", ".version"}) {
        fs::remove(retired, ec);
    }
    // ponytail: shaders reloaded before the restart already come from the new build
    const bool ok = update({.name = "game",
                            .root = ".",
                            .tmp = ".update",
                            .cache = fs::path("cache") / "game_hashes.txt",
                            .manifest_url = UPDATE_CHANNEL YATAIDON_UPDATE_CHECKSUMS,
                            .file_urls = {},
                            .archive_url = UPDATE_CHANNEL + archive,
                            .all_or_nothing = true});
    if (any_updated_ && !stop_) {
        notify(ok ? "Update installed, restart to apply" : "Update available");
    }
}
#else
void Updater::update_game() {}
#endif

void Updater::scan_skins() {
    std::error_code ec;
    if (!fs::exists("Skins", ec)) {
        return;
    }
    for (const auto& entry : fs::directory_iterator("Skins", ec)) {
        if (ec || !entry.is_directory()) {
            continue;
        }

        std::ifstream repo_file(entry.path() / ".skin-repo");
        if (!repo_file) {
            continue;
        }
        std::string repo_url, branch;
        std::getline(repo_file, repo_url);
        std::getline(repo_file, branch);
        trim(repo_url);
        trim(branch);
        if (repo_url.empty()) {
            continue;
        }
        if (branch.empty()) {
            branch = "main";
        }

        if (stop_) {
            break;
        }
        update_skin(entry.path(), strip_dot_git(repo_url), branch);
    }
}

bool Updater::available() {
    return true;
}

void Updater::begin_pass() {
    if (thread_.joinable()) {
        thread_.join();
    }
    {
        std::scoped_lock lock(status_mutex_);
        failed_.clear();
        files_updated_ = 0;
    }
    started_ = true;
    running_ = true;
    any_updated_ = false;
    files_changed_ = false;
    stop_ = false;
}

void Updater::run(std::function<void()> pass) {
    begin_pass();
    thread_ = std::thread([this, pass = std::move(pass)] {
#ifdef _WIN32
        // below the game for CPU time: a pass without a hash cache reads every file
        win32_lower_thread_priority();
#endif
        try {
            pass();
        } catch (const std::exception& e) {
            spdlog::error("Update: unhandled exception: {}", e.what());
        }
        clear_session_pool();
        running_ = false;
        set_current_skin({});
    });
}

void Updater::start() {
    if (!running_.load()) {
        run([this] { scan_skins(); });
    }
}

void Updater::start_game() {
    if (!running_.load()) {
        run([this] { update_game(); });
    }
}

void Updater::download(std::vector<Request> requests) {
    begin_pass();
    thread_ = std::thread([this, requests = std::move(requests)] {
        for (const Request& r : requests) {
            if (stop_) {
                break;
            }
            const fs::path dir = fs::path("Skins") / r.name;
            std::error_code ec;
            fs::create_directories(dir, ec);
            if (!fs::exists(dir / ".skin-repo", ec)) {
                std::ofstream(dir / ".skin-repo") << r.url << '\n';
            }
            bool ok = false;
            try {
                ok = update_skin(dir, strip_dot_git(r.url), r.branch);
            } catch (const std::exception& e) {
                spdlog::error("Skin download ({}): {}", r.name, e.what());
            }
            if (!ok) {
                std::scoped_lock lock(status_mutex_);
                failed_.push_back(r.name);
            }
        }
        clear_session_pool();
        running_ = false;
        set_current_skin({});
    });
}

bool Updater::in_progress() {
    return running_.load();
}

bool Updater::finished() {
    return started_.load() && !running_.load();
}

bool Updater::applying_updates() {
    return running_.load() && any_updated_.load();
}

bool Updater::updated_this_pass() {
    return files_changed_.load();
}

Updater::Status Updater::snapshot() {
    Status s;
    s.running = running_.load();
    s.finished = finished();
    s.any_updated = files_changed_.load();
    std::scoped_lock lock(status_mutex_);
    s.current_skin = current_skin_;
    s.current_file = current_file_;
    s.files_updated = files_updated_;
    s.files_done = files_done_;
    s.files_total = files_total_;
    s.failed = failed_;
    return s;
}

void Updater::shutdown() {
    stop_ = true;
    if (thread_.joinable()) {
        thread_.join();
    }
}

Updater skin_updater;
Updater game_updater;

#else // no HTTP client

bool Updater::available() {
    return false;
}
void Updater::start() {}
void Updater::start_game() {}
void Updater::download(std::vector<Request>) {}
bool Updater::in_progress() {
    return false;
}
bool Updater::finished() {
    return true;
}
bool Updater::applying_updates() {
    return false;
}
bool Updater::updated_this_pass() {
    return false;
}
Updater::Status Updater::snapshot() {
    Status s;
    s.finished = true;
    return s;
}
void Updater::shutdown() {}

Updater skin_updater;
Updater game_updater;

#endif
