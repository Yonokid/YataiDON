#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <spdlog/spdlog.h>
#include <stdexcept>
#include <thread>
#include <utility>

#include "../../platform/platform.h"
#include "filesystem.h"

namespace {
    std::atomic<uint64_t> persisted_revision{0};

    using Entries = std::vector<SongListEntry>;

    fs::path song_list_destination(fs::path path) {
        fs::path native;
        if (platform_resolve_file_path(path, native)) {
            return native;
        }
        path = fs::absolute(path);

        for (int depth = 0; depth < 40; ++depth) {
            path = fs::weakly_canonical(path);
            std::error_code ec;
            const auto status = fs::symlink_status(path, ec);

            if (ec && ec != std::errc::no_such_file_or_directory) {
                throw fs::filesystem_error("Cannot inspect song list", path, ec);
            }

            if (!fs::is_symlink(status)) {
                return path;
            }

            auto target = fs::read_symlink(path);
            path = target.is_absolute() ? std::move(target) : path.parent_path() / target;
        }

        throw fs::filesystem_error("Cannot resolve song list", path,
                                   std::make_error_code(std::errc::too_many_symbolic_link_levels));
    }

    std::optional<fs::path> resolve_song_list(const fs::path& path) {
        try {
            return song_list_destination(path);
        } catch (const fs::filesystem_error& e) {
            spdlog::error("Cannot resolve song list {}: {}", path.string(), e.what());
            return std::nullopt;
        }
    }

    Entries read_file(const fs::path& path) {
        Entries entries;
        std::ifstream file(path);
        std::string line;
        while (std::getline(file, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }

            if (line.starts_with("\xEF\xBB\xBF")) {
                line.erase(0, 3);
            }

            const size_t title = line.find('|');
            const size_t subtitle = title == std::string::npos ? title : line.find('|', title + 1);
            if (subtitle == std::string::npos) {
                continue;
            }

            entries.push_back(
                {line.substr(0, title), line.substr(title + 1, subtitle - title - 1), line.substr(subtitle + 1)});
        }

        return entries;
    }

    uintmax_t write_file(const fs::path& path, const Entries& entries, std::ios::openmode mode = std::ios::trunc) {
        std::ofstream out(path, mode);

        for (const auto& entry : entries) {
            out << entry.hash << '|' << entry.title << '|' << entry.subtitle << '\n';
        }

        out.flush();
        const auto size = static_cast<uintmax_t>(out.tellp());

        if (!out) {
            throw std::runtime_error("Failed to write song list");
        }

        out.close();

        if (!out) {
            throw std::runtime_error("Failed to close song list");
        }
        return size;
    }

    void overwrite_file(const fs::path& path, const Entries& entries) {
        const uintmax_t size = write_file(path, entries, std::ios::in | std::ios::out);
        std::error_code ec;
        if (fs::file_size(path, ec) != size) {
            fs::resize_file(path, size, ec);
            if (ec) {
                write_file(path, entries);
            }
        }
    }

    class SongListWriter {
        struct State {
            uint64_t revision = 0;
            uint64_t disk_revision = 0;
            std::shared_ptr<const Entries> pending;
            std::shared_ptr<const Entries> persisting;
        };

        struct Job {
            fs::path path;
            std::shared_ptr<const Entries> entries;
            uint64_t revision;
            std::optional<Entries> expected;
            std::stop_token cancellation;
            std::shared_ptr<State> state;
        };

        std::mutex mutex;
        std::condition_variable wake;
        std::map<fs::path, std::shared_ptr<State>> states;
        std::deque<Job> jobs;
        bool stopping = false;
        std::jthread worker;

        std::shared_ptr<State> state_for(const fs::path& path) {
            {
                std::scoped_lock lock(mutex);

                if (auto found = states.find(path); found != states.end()) {
                    return found->second;
                }
            }

            std::error_code ec;
            const bool shared_file = fs::hard_link_count(path, ec) > 1 && !ec;

            for (;;) {
                std::map<fs::path, std::shared_ptr<State>> known;

                {
                    std::scoped_lock lock(mutex);

                    if (auto found = states.find(path); found != states.end()) {
                        return found->second;
                    }

                    if (!shared_file) {
                        return states.emplace(path, std::make_shared<State>()).first->second;
                    }

                    known = states;
                }

                std::shared_ptr<State> state;

                for (const auto& [other_path, other_state] : known) {
                    if (fs::equivalent(path, other_path, ec)) {
                        state = other_state;
                        break;
                    }
                }

                std::scoped_lock lock(mutex);

                if (states.size() != known.size()) {
                    continue;
                }

                if (!state) {
                    state = std::make_shared<State>();
                }

                return states.emplace(path, std::move(state)).first->second;
            }
        }

        bool current(const Job& job) {
            std::scoped_lock lock(mutex);
            return !job.cancellation.stop_requested() && job.state->revision == job.revision;
        }

        void persist(const Job& job) {
            if (!current(job)) {
                return;
            }

            const auto& destination = job.path;

            if (job.expected && read_file(destination) != *job.expected) {
                return;
            }

            if (fs::exists(destination)) {
                {
                    std::scoped_lock lock(mutex);
                    auto& state = *job.state;

                    if (job.cancellation.stop_requested() || state.revision != job.revision) {
                        return;
                    }

                    state.persisting = job.entries;
                    ++state.disk_revision;
                }

                // Keeping the inode preserves ACLs, extended attributes, and shared hard links.
                overwrite_file(destination, *job.entries);
                ++persisted_revision;
                return;
            }

            auto temporary = destination;

            temporary +=
                ".yataidon-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".tmp";

            try {
                write_file(temporary, *job.entries);

                if ((!job.expected || read_file(destination) == *job.expected) && current(job)) {
                    fs::rename(temporary, destination);
                    ++persisted_revision;
                }
            } catch (...) {
                std::error_code ec;
                fs::remove(temporary, ec);
                throw;
            }

            std::error_code ec;
            fs::remove(temporary, ec);
        }

        void process(const Job& job) {
            try {
                persist(job);
            } catch (const std::exception& e) {
                spdlog::error("Failed to save song list {}: {}", job.path.string(), e.what());
            } catch (...) {
                spdlog::error("Failed to save song list {}", job.path.string());
            }

            std::scoped_lock lock(mutex);
            auto& state = *job.state;

            if (state.persisting) {
                state.persisting.reset();
                ++state.disk_revision;
            }

            if (!job.expected && state.revision == job.revision) {
                state.pending.reset();
            }
        }

        void run() {
            for (;;) {
                Job job;

                {
                    std::unique_lock lock(mutex);
                    wake.wait(lock, [this] { return stopping || !jobs.empty(); });

                    if (jobs.empty()) {
                        return;
                    }

                    job = std::move(jobs.front());
                    jobs.pop_front();
                }

                process(job);
            }
        }

        void submitted() { wake.notify_one(); }

    public:
        SongListWriter() {
            // Jobs may still log while the writer drains during static destruction.
            (void)spdlog::default_logger();
            worker = std::jthread([this] { run(); });
        }

        ~SongListWriter() { stop(); }

        void stop() {
            {
                std::scoped_lock lock(mutex);
                stopping = true;
            }

            wake.notify_one();

            if (worker.joinable()) {
                worker.join();
            }
        }

        SongListSnapshot read(const fs::path& path) {
            const auto shared_state = state_for(path);

            for (;;) {
                uint64_t revision;
                uint64_t disk_revision;

                {
                    std::scoped_lock lock(mutex);
                    const auto& state = *shared_state;

                    if (state.pending) {
                        return {*state.pending, state.revision};
                    }

                    if (state.persisting) {
                        return {*state.persisting, state.revision};
                    }

                    revision = state.revision;
                    disk_revision = state.disk_revision;
                }

                auto entries = read_file(path);

                {
                    std::scoped_lock lock(mutex);
                    const auto& state = *shared_state;

                    if (state.revision == revision && state.disk_revision == disk_revision && !state.pending &&
                        !state.persisting) {
                        return {std::move(entries), revision};
                    }
                }
            }
        }

        void write(fs::path path, Entries entries) {
            auto shared_state = state_for(path);
            auto data = std::make_shared<const Entries>(std::move(entries));

            {
                std::scoped_lock lock(mutex);
                auto& state = *shared_state;
                ++state.revision;
                state.pending = data;

                jobs.push_back(
                    {std::move(path), std::move(data), state.revision, std::nullopt, {}, std::move(shared_state)});
            }

            submitted();
        }

        void normalize(fs::path path, SongListSnapshot expected, Entries entries, std::stop_token cancellation) {
            auto shared_state = state_for(path);
            auto data = std::make_shared<const Entries>(std::move(entries));

            {
                std::scoped_lock lock(mutex);

                if (cancellation.stop_requested() || shared_state->revision != expected.revision) {
                    return;
                }

                jobs.push_back({std::move(path), std::move(data), expected.revision, std::move(expected.entries),
                                std::move(cancellation), std::move(shared_state)});
            }

            submitted();
        }
    };

    std::atomic<bool> song_lists_used = false;

    SongListWriter& song_lists() {
        static SongListWriter writer;
        song_lists_used = true;
        return writer;
    }
} // namespace

namespace {
    std::string g_song_list_account; // access code whose lists own this credit
    fs::path g_favorites_folder;
    fs::path g_recent_folder;
    std::mutex g_song_list_account_mutex;
    std::map<fs::path, SongListSnapshot> g_account_lists; // online lists live in memory, never on disk

    bool is_account_folder(const fs::path& folder) {
        return !g_song_list_account.empty() && ((!g_favorites_folder.empty() && folder == g_favorites_folder) ||
                                                (!g_recent_folder.empty() && folder == g_recent_folder));
    }

    bool is_account_file(const fs::path& file) {
        return is_account_folder(file.parent_path()) && file.filename() == "song_list_" + g_song_list_account + ".txt";
    }
} // namespace

SongListSnapshot read_song_list_snapshot(const fs::path& path) {
    {
        std::scoped_lock lock(g_song_list_account_mutex);
        if (is_account_file(path)) {
            return g_account_lists[path];
        }
    }
    if (auto destination = resolve_song_list(path)) {
        return song_lists().read(*destination);
    }

    return {};
}

std::vector<SongListEntry> read_song_list(const fs::path& path) {
    return read_song_list_snapshot(path).entries;
}

void queue_song_list_write(const fs::path& path, const std::vector<SongListEntry>& entries) {
    {
        std::scoped_lock lock(g_song_list_account_mutex);
        if (is_account_file(path)) {
            auto& list = g_account_lists[path];
            list.entries = entries;
            ++list.revision;
            return;
        }
    }
    if (auto destination = resolve_song_list(path)) {
        song_lists().write(std::move(*destination), entries);
    }
}

void stop_song_list_writing() {
    if (song_lists_used) {
        song_lists().stop();
    }
}

void normalize_song_list(const fs::path& path, SongListSnapshot expected, std::vector<SongListEntry> entries,
                         std::stop_token cancellation) {
    {
        std::scoped_lock lock(g_song_list_account_mutex);
        if (is_account_file(path)) {
            if (auto& list = g_account_lists[path]; list.revision == expected.revision) {
                list.entries = std::move(entries);
            }
            return;
        }
    }
    if (auto destination = resolve_song_list(path)) {
        song_lists().normalize(std::move(*destination), std::move(expected), std::move(entries),
                               std::move(cancellation));
    }
}

void set_song_list_account(const std::string& access_code) {
    std::scoped_lock lock(g_song_list_account_mutex);
    if (g_song_list_account != access_code) {
        g_account_lists.clear();
    }
    g_song_list_account = access_code;
}

std::string song_list_account() {
    std::scoped_lock lock(g_song_list_account_mutex);
    return g_song_list_account;
}

void set_song_list_folders(const fs::path& favorites, const fs::path& recent) {
    std::scoped_lock lock(g_song_list_account_mutex);
    g_favorites_folder = favorites;
    g_recent_folder = recent;
}

void write_account_song_lists(const std::string& access_code, const std::vector<std::string>& favorites,
                              const std::vector<std::string>& recent) {
    set_song_list_account(access_code);
    fs::path favorites_folder;
    fs::path recent_folder;
    {
        std::scoped_lock lock(g_song_list_account_mutex);
        favorites_folder = g_favorites_folder;
        recent_folder = g_recent_folder;
    }
    auto write = [](const fs::path& folder, const std::vector<std::string>& hashes) {
        if (folder.empty()) {
            return;
        }
        std::vector<SongListEntry> entries;
        entries.reserve(hashes.size());
        for (const std::string& hash : hashes) {
            entries.push_back({hash, "", ""});
        }
        queue_song_list_write(song_list_file(folder), entries);
    };
    write(favorites_folder, favorites);
    write(recent_folder, recent);
}

fs::path song_list_file(const fs::path& folder) {
    std::scoped_lock lock(g_song_list_account_mutex);
    if (!is_account_folder(folder)) {
        return folder / "song_list.txt";
    }
    return folder / ("song_list_" + g_song_list_account + ".txt");
}

bool is_song_list_file(const fs::path& file) {
    std::scoped_lock lock(g_song_list_account_mutex);
    const std::string name = is_account_folder(file.parent_path()) ? "song_list_" + g_song_list_account + ".txt"
                                                                   : std::string("song_list.txt");
    return file.filename() == name;
}

uint64_t song_list_write_revision() {
    return persisted_revision.load();
}

void init_song_list_writer() {
    song_lists();
}
