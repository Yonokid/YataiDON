#include "datafs.h"

#include <3ds.h>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <sys/iosupport.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>

#include "card_log.h"
#include "card_names.h"
#include "picture_names.h"

namespace {

    constexpr std::string_view DEVICE = "data:";

    std::atomic<bool> skin_image_in_use{false};

    std::mutex working_directory_mutex;
    std::string working_directory = "/";
    // The names in each folder of the card, read once: a question to the card costs about 4.6 ms. Nothing else writes
    // there while the game runs. Keys are lower case, since the card does not tell cases apart.
    CardNames sd_names;

    std::atomic<unsigned> sd_opens{0};
    std::atomic<unsigned> rom_opens{0};
    std::atomic<unsigned> sd_writes{0};
    std::atomic<unsigned> lookups_skipped{0};
    std::atomic<unsigned> stats{0};
    std::atomic<unsigned> dir_opens{0};
    std::atomic<unsigned> dir_entries{0};

    struct File {
        int fd;
        bool emptied; // see open_emptied(): the file still holds one byte, which the first write replaces
        bool log;
    };

    // Forgotten whenever the file changes through this device, the only way the game changes the card. Asking again can
    // wait 200 ms behind a folder's charts.
    std::mutex stat_cache_mutex;
    std::unordered_map<std::string, struct stat> stat_cache;
    std::unordered_map<int, std::string> written_fds;

    struct Directory {
        DIR* sd;
        bool sd_done; // the card's part has been listed: asked again, libctru would ask the card again
        DIR* rom;
        std::string* path;
        picture_names::Folder* pictures;
        uint32_t next_picture;
    };

    std::string inside(const char* raw) {
        std::string_view path = raw;
        if (path.starts_with(DEVICE)) {
            path.remove_prefix(DEVICE.size());
        }
        // std::filesystem takes "data:/x" for a relative path, so absolute() makes "data:/data:/x" of it.
        while (path.starts_with('/') && path.substr(1).starts_with(DEVICE)) {
            path.remove_prefix(1 + DEVICE.size());
        }
        std::string joined;
        if (!path.starts_with('/')) {
            std::scoped_lock lock(working_directory_mutex);
            joined = working_directory;
            joined += '/';
        }
        joined += path;

        std::string result;
        size_t start = 0;
        while (start < joined.size()) {
            size_t end = joined.find('/', start);
            if (end == std::string::npos) {
                end = joined.size();
            }
            const std::string_view part(joined.data() + start, end - start);
            if (part == "..") {
                const size_t cut = result.rfind('/');
                result.erase(cut == std::string::npos ? 0 : cut);
            } else if (!part.empty() && part != ".") {
                result += '/';
                result += part;
            }
            start = end + 1;
        }
        if (result.empty()) {
            return "/";
        }
        // Its files live in 256 subfolders by the first two characters of their name: the card reads a folder from its
        // start on every lookup.
        constexpr std::string_view LOUDNESS = "/cache/loudness/";
        if (result.starts_with(LOUDNESS) && result.size() > LOUDNESS.size() + 2 &&
            result.find('/', LOUDNESS.size()) == std::string::npos) {
            result.insert(LOUDNESS.size(), result.substr(LOUDNESS.size(), 2) + "/");
        }
        return result;
    }

    // Joined to the working directory an empty path would name the data folder, and a song without a preview picture
    // would get an empty frame.
    bool names_nothing(struct _reent* r, const char* raw) {
        if (raw != nullptr && raw[0] != '\0') {
            return false;
        }
        r->_errno = ENOENT;
        return true;
    }

    std::string on_sd(const std::string& path) {
        return path == "/" ? std::string(datafs::SD_ROOT) : datafs::SD_ROOT + path;
    }

    std::string folded(std::string_view text) {
        std::string result(text);
        for (char& letter : result) {
            if (letter >= 'A' && letter <= 'Z') {
                letter = static_cast<char>(letter - 'A' + 'a');
            }
        }
        return result;
    }

    void forget_stat(const std::string& path, bool with_contents) {
        const std::string key = folded(path);
        std::scoped_lock lock(stat_cache_mutex);
        stat_cache.erase(key);
        if (with_contents) {
            const std::string prefix = key + '/';
            std::erase_if(stat_cache, [&](const auto& entry) { return entry.first.starts_with(prefix); });
        }
    }

    bool forget_written(int fd, bool closing) {
        std::string path;
        {
            std::scoped_lock lock(stat_cache_mutex);
            const auto found = written_fds.find(fd);
            if (found == written_fds.end()) {
                return false;
            }
            path = found->second;
            if (closing) {
                written_fds.erase(found);
            }
        }
        forget_stat(path, false);
        return true;
    }

    void note(const std::string& what) {
        std::printf("data folder: %s\n", what.c_str());
        card_log::line("data folder: %s", what.c_str());
    }

    // The next entry of a folder on the card (`folder` for the log). libctru gives up on a name of more than 254 bytes,
    // which some 85 Japanese characters are and the card allows, and on one it cannot convert. That is not the end of
    // the folder, though it looked like it and hid every song behind such a name: libctru is past the name by then.
    const dirent* next_entry(DIR* directory, const std::string& folder) {
        for (;;) {
            errno = 0;
            const dirent* entry = readdir(directory);
            if (entry != nullptr || (errno != ENAMETOOLONG && errno != EILSEQ)) {
                return entry;
            }
            static std::mutex said_mutex;
            static std::unordered_set<std::string> said;
            const std::scoped_lock lock(said_mutex);
            if (said.insert(folded(folder)).second) {
                note("left out a name in " + folder + " that is longer than 254 bytes or not text");
            }
        }
    }

    std::string listing_key(const std::string& folder) {
        return folder == "/" ? std::string() : folded(folder);
    }

    // Nothing when the card could not be asked: then the caller asks about the file itself.
    std::optional<CardNames::Names> read_names(const std::string& key) {
        CardNames::Names names;
        DIR* directory = opendir(on_sd(key.empty() ? "/" : key).c_str());
        if (directory == nullptr) {
            if (errno != ENOENT && errno != ENOTDIR) {
                return std::nullopt;
            }
            return names;
        }
        const std::string folder = key.empty() ? "/" : key;
        while (const dirent* entry = next_entry(directory, folder)) {
            names.insert(folded(entry->d_name));
        }
        const bool complete = errno == 0 || errno == ENOENT; // the card's file system ends a folder with ENOENT
        closedir(directory);
        return complete ? std::optional(std::move(names)) : std::nullopt;
    }

    template<typename Visit>
    void each_step(const std::string& path, Visit visit) {
        size_t start = 1;
        while (start < path.size()) {
            size_t end = path.find('/', start);
            if (end == std::string::npos) {
                end = path.size();
            }
            if (!visit(start == 1 ? std::string("/") : path.substr(0, start - 1), path.substr(start, end - start))) {
                return;
            }
            start = end + 1;
        }
    }

    bool sd_may_have(const std::string& path) {
        if (path == "/") {
            return true;
        }
        bool there = true;
        each_step(path, [&](const std::string& folder, const std::string& name) {
            const std::optional<bool> known = sd_names.has(listing_key(folder), folded(name), read_names);
            there = known.value_or(true);
            return known.has_value() && there;
        });
        if (!there) {
            lookups_skipped.fetch_add(1, std::memory_order_relaxed);
        }
        return there;
    }

    void note_sd_entry(const std::string& path) {
        forget_stat(path, false);
        each_step(path, [&](const std::string& folder, const std::string& name) {
            sd_names.add(listing_key(folder), folded(name));
            return true;
        });
    }

    void forget_sd_entry(const std::string& path) {
        forget_stat(path, true);
        const size_t slash = path.rfind('/');
        sd_names.remove(folded(path.substr(0, slash)), folded(path.substr(slash + 1)));
    }

    int stat_either(const std::string& path, struct stat* status) {
        {
            std::scoped_lock lock(stat_cache_mutex);
            if (const auto found = stat_cache.find(folded(path)); found != stat_cache.end()) {
                *status = found->second;
                return 0;
            }
        }
        if (sd_may_have(path) && stat(on_sd(path).c_str(), status) == 0) {
            std::scoped_lock lock(stat_cache_mutex);
            stat_cache[folded(path)] = *status;
            return 0;
        }
        if (stat(datafs::in_build(path).c_str(), status) == 0) {
            return 0;
        }
        const int error = errno;
        const picture_names::Kind kind = picture_names::find(path);
        if (kind == picture_names::Kind::NOTHING) {
            errno = error;
            return -1;
        }
        std::memset(status, 0, sizeof(*status));
        status->st_mode = kind == picture_names::Kind::FOLDER ? S_IFDIR : S_IFREG;
        return 0;
    }

    bool make_sd_parents(const std::string& path) {
        size_t slash = path.find('/', 1);
        while (slash != std::string::npos) {
            const std::string parent = path.substr(0, slash);
            if (!sd_may_have(parent)) {
                if (mkdir(on_sd(parent).c_str(), 0777) != 0 && errno != EEXIST) {
                    return false;
                }
                note_sd_entry(parent);
            }
            slash = path.find('/', slash + 1);
        }
        return true;
    }

    int fail(struct _reent* r) {
        r->_errno = errno;
        return -1;
    }

    enum Op {
        OPEN,
        CLOSE,
        WRITE,
        SYNC,
        CHANGE
    };

    struct Timed {
        explicit Timed(Op op, const char* path = nullptr)
            : op(op), path(path), writes(op == CHANGE || op == SYNC || op == WRITE), start(svcGetSystemTick()) {}
        ~Timed() {
            const double ms = static_cast<double>(svcGetSystemTick() - start) * 1000.0 / SYSCLOCK_ARM11;
            if (writes && ms >= 50.0) {
                const char* const name = op == CHANGE  ? "change"
                                         : op == SYNC  ? "sync"
                                         : op == WRITE ? "write"
                                         : op == OPEN  ? "create"
                                                       : "close";
                std::printf("file %s: %s %.0f ms\n", name, path ? path : "(open file)", ms);
            }
        }
        Timed(const Timed&) = delete;
        Timed& operator=(const Timed&) = delete;
        Op op;
        const char* path;
        bool writes;
        u64 start;
    };

    // Emptying a file gives its clusters back, and a write that needs a new one can take the card 1.1 s, in which
    // nothing else is read: the list of recently played songs is written while the chosen song's transition loads, and
    // the frame that read its scripts took 1.16 s; the log's first write held every start for that long. So
    // these two are cut to one byte, which keeps the first cluster (32 kB on most cards), and the first write replaces
    // that byte. Until then the file counts as empty here, and is emptied if it is closed like that (File::emptied,
    // settle()). Only they: after a power cut in between one stale byte is left, which their readers pass over.
    // -1 when there is nothing to keep, or it did not work: then the file is opened as usual.
    int open_emptied(const std::string& path, int flags, int mode) {
        if ((path != "/latest.log" && !path.ends_with("/song_list.txt")) || (flags & O_TRUNC) == 0 ||
            (flags & (O_APPEND | O_EXCL)) != 0 || (flags & O_ACCMODE) == O_RDONLY || !sd_may_have(path)) {
            return -1;
        }
        const int fd = open(on_sd(path).c_str(), flags & ~(O_TRUNC | O_CREAT), mode);
        if (fd < 0) {
            return -1;
        }
        struct stat status;
        if (fstat(fd, &status) == 0 && status.st_size > 0 && (status.st_size == 1 || ftruncate(fd, 1) == 0)) {
            return fd;
        }
        close(fd);
        return -1;
    }

    // Anything but a write at the file's start needs the file to be really empty.
    void settle(File& file) {
        if (file.emptied) {
            file.emptied = false;
            ftruncate(file.fd, 0);
        }
    }

    bool write_log(int fd, const char* text, size_t length) {
        const u64 start = svcGetSystemTick();
        const bool written = write(fd, text, length) == static_cast<ssize_t>(length);
        const double ms = static_cast<double>(svcGetSystemTick() - start) * 1000.0 / SYSCLOCK_ARM11;
        if (ms >= 500.0) {
            std::printf("file write: latest.log %.0f ms\n", ms);
        }
        return written;
    }

    int data_open(struct _reent* r, void* file_struct, const char* raw, int flags, int mode) {
        Timed timed(OPEN, raw);
        if (names_nothing(r, raw)) {
            return -1;
        }
        auto* file = static_cast<File*>(file_struct);
        file->emptied = file->log = false;
        const std::string path = inside(raw);
        const bool writes = (flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC | O_APPEND)) != 0;
        timed.writes = writes;
        if (writes) {
            if (!make_sd_parents(path)) {
                return fail(r);
            }
            file->fd = open_emptied(path, flags, mode);
            // spdlog closes the emptied log and opens it again to append: an empty line keeps the cluster over that.
            file->emptied = file->fd >= 0 && !(path == "/latest.log" && write(file->fd, "\n", 1) == 1);
            if (file->fd < 0) {
                file->fd = open(on_sd(path).c_str(), flags, mode);
            }
            if (file->fd < 0) {
                return fail(r);
            }
            file->log = path == "/latest.log" && (flags & O_APPEND) != 0;
            if (file->log) {
                card_log::set_file(file->fd, write_log);
            }
            note_sd_entry(path);
            {
                std::scoped_lock lock(stat_cache_mutex);
                written_fds[file->fd] = path;
            }
            sd_writes.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        file->fd = sd_may_have(path) ? open(on_sd(path).c_str(), flags, mode) : -1;
        if (file->fd >= 0) {
            sd_opens.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        file->fd = open(datafs::in_build(path).c_str(), flags, mode);
        if (file->fd < 0) {
            return fail(r);
        }
        rom_opens.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }

    int data_close(struct _reent* r, void* fd) {
        Timed timed(CLOSE);
        auto* file = static_cast<File*>(fd);
        const int descriptor = file->fd;
        settle(*file);
        if (file->log) {
            card_log::set_file(-1, nullptr);
        }
        timed.writes = forget_written(descriptor, true);
        return close(descriptor) == 0 ? 0 : fail(r);
    }

    ssize_t data_write(struct _reent* r, void* fd, const char* data, size_t length) {
        auto* file = static_cast<File*>(fd);
        if (file->log) {
            card_log::add(data, length);
            return static_cast<ssize_t>(length);
        }
        const Timed timed(WRITE);
        if (file->emptied && length > 0 && lseek(file->fd, 0, SEEK_CUR) != 0) {
            settle(*file);
        }
        const ssize_t written = write(file->fd, data, length);
        if (written > 0) {
            file->emptied = false;
        }
        return written >= 0 ? written : fail(r);
    }

    ssize_t data_read(struct _reent* r, void* fd, char* data, size_t length) {
        settle(*static_cast<File*>(fd));
        const ssize_t count = read(static_cast<File*>(fd)->fd, data, length);
        return count >= 0 ? count : fail(r);
    }

    off_t data_seek(struct _reent* r, void* fd, off_t position, int whence) {
        if (whence == SEEK_END) {
            settle(*static_cast<File*>(fd));
        }
        const off_t result = lseek(static_cast<File*>(fd)->fd, position, whence);
        return result >= 0 ? result : fail(r);
    }

    int data_fstat(struct _reent* r, void* fd, struct stat* status) {
        const auto* file = static_cast<File*>(fd);
        if (fstat(file->fd, status) != 0) {
            return fail(r);
        }
        if (file->emptied) {
            status->st_size = 0;
        }
        return 0;
    }

    int data_stat(struct _reent* r, const char* raw, struct stat* status) {
        if (names_nothing(r, raw)) {
            return -1;
        }
        stats.fetch_add(1, std::memory_order_relaxed);
        return stat_either(inside(raw), status) == 0 ? 0 : fail(r);
    }

    int data_unlink(struct _reent* r, const char* raw) {
        const Timed timed(CHANGE, raw);
        const std::string path = inside(raw);
        if (unlink(on_sd(path).c_str()) != 0) {
            return fail(r);
        }
        forget_sd_entry(path);
        return 0;
    }

    int data_rmdir(struct _reent* r, const char* raw) {
        const Timed timed(CHANGE, raw);
        const std::string path = inside(raw);
        if (rmdir(on_sd(path).c_str()) != 0) {
            return fail(r);
        }
        forget_sd_entry(path);
        return 0;
    }

    int data_chdir(struct _reent* r, const char* raw) {
        if (names_nothing(r, raw)) {
            return -1;
        }
        const std::string path = inside(raw);
        struct stat status;
        if (stat_either(path, &status) != 0) {
            return fail(r);
        }
        if (!S_ISDIR(status.st_mode)) {
            r->_errno = ENOTDIR;
            return -1;
        }
        std::scoped_lock lock(working_directory_mutex);
        working_directory = path;
        return 0;
    }

    int data_rename(struct _reent* r, const char* raw_from, const char* raw_to) {
        const Timed timed(CHANGE, raw_to);
        const std::string to = inside(raw_to);
        if (!make_sd_parents(to)) {
            return fail(r);
        }
        const std::string from = inside(raw_from);
        const std::string sd_from = on_sd(from);
        const std::string sd_to = on_sd(to);
        // The card's file system refuses to rename onto an existing file, where POSIX replaces it (a
        // loudness cache file could not be renewed and its temporary file stayed behind).
        struct stat source;
        struct stat target;
        // A new name that differs in upper and lower case only is the same file there, and stays.
        // Looked for only if it may be there: each look goes through a folder of hundreds of songs again.
        if (folded(from) != folded(to) && sd_may_have(to) && stat(sd_from.c_str(), &source) == 0 &&
            S_ISREG(source.st_mode) && stat(sd_to.c_str(), &target) == 0 && S_ISREG(target.st_mode) &&
            unlink(sd_to.c_str()) == 0) {
            forget_sd_entry(to); // the rename may still fail
        }
        if (rename(sd_from.c_str(), sd_to.c_str()) != 0) {
            return fail(r);
        }
        forget_sd_entry(from);
        forget_sd_entry(to);
        note_sd_entry(to);
        return 0;
    }

    int data_mkdir(struct _reent* r, const char* raw, int mode) {
        const Timed timed(CHANGE, raw);
        const std::string path = inside(raw);
        struct stat status;
        if (stat_either(path, &status) == 0) {
            r->_errno = EEXIST;
            return -1;
        }
        if (!make_sd_parents(path) || mkdir(on_sd(path).c_str(), static_cast<mode_t>(mode)) != 0) {
            return fail(r);
        }
        note_sd_entry(path);
        return 0;
    }

    DIR_ITER* data_diropen(struct _reent* r, DIR_ITER* state, const char* raw) {
        if (names_nothing(r, raw)) {
            return nullptr;
        }
        dir_opens.fetch_add(1, std::memory_order_relaxed);
        auto* directory = static_cast<Directory*>(state->dirStruct);
        const std::string path = inside(raw);
        directory->sd = sd_may_have(path) ? opendir(on_sd(path).c_str()) : nullptr;
        directory->sd_done = directory->sd == nullptr;
        directory->rom = opendir(datafs::in_build(path).c_str());
        picture_names::Folder pictures = picture_names::folder(path);
        if (directory->sd == nullptr && directory->rom == nullptr && !pictures) {
            r->_errno = ENOENT;
            return nullptr;
        }
        directory->pictures = pictures ? new picture_names::Folder(std::move(pictures)) : nullptr;
        directory->next_picture = 0;
        directory->path = new std::string(path);
        return state;
    }

    int data_dirreset(struct _reent*, DIR_ITER* state) {
        auto* directory = static_cast<Directory*>(state->dirStruct);
        if (directory->sd != nullptr) {
            rewinddir(directory->sd);
        }
        directory->sd_done = directory->sd == nullptr;
        if (directory->rom != nullptr) {
            rewinddir(directory->rom);
        }
        directory->next_picture = 0;
        return 0;
    }

    int put_entry(const char* name, bool folder, char* filename, struct stat* status) {
        std::strncpy(filename, name, NAME_MAX);
        if (status != nullptr) {
            std::memset(status, 0, sizeof(*status));
            status->st_mode = folder ? S_IFDIR : S_IFREG;
        }
        return 0;
    }

    int data_dirnext(struct _reent* r, DIR_ITER* state, char* filename, struct stat* status) {
        dir_entries.fetch_add(1, std::memory_order_relaxed);
        auto* directory = static_cast<Directory*>(state->dirStruct);
        while (!directory->sd_done) {
            const dirent* entry = next_entry(directory->sd, *directory->path);
            if (entry == nullptr) {
                directory->sd_done = true;
                break;
            }
            // A Mac copying to the card writes a "._name" file of its own data beside every file and folder.
            // They looked like charts: every song of a pack had an empty twin.
            if (entry->d_name[0] == '.' && entry->d_name[1] == '_') {
                continue;
            }
            return put_entry(entry->d_name, entry->d_type == DT_DIR, filename, status);
        }
        const auto listed_from_card = [directory](const char* name) {
            const std::string& folder = *directory->path;
            return directory->sd != nullptr && sd_may_have((folder == "/" ? folder : folder + "/") + name);
        };
        while (directory->rom != nullptr) {
            const dirent* entry = readdir(directory->rom);
            if (entry == nullptr) {
                break;
            }
            if (!listed_from_card(entry->d_name)) {
                return put_entry(entry->d_name, entry->d_type == DT_DIR, filename, status);
            }
        }
        while (directory->pictures != nullptr && directory->next_picture < directory->pictures->count) {
            const picture_names::Entry entry = picture_names::entry(*directory->pictures, directory->next_picture++);
            if (!listed_from_card(entry.name)) {
                return put_entry(entry.name, entry.folder, filename, status);
            }
        }
        r->_errno = ENOENT;
        return -1;
    }

    int data_dirclose(struct _reent*, DIR_ITER* state) {
        auto* directory = static_cast<Directory*>(state->dirStruct);
        if (directory->sd != nullptr) {
            closedir(directory->sd);
        }
        if (directory->rom != nullptr) {
            closedir(directory->rom);
        }
        delete directory->pictures;
        delete directory->path;
        return 0;
    }

    int data_statvfs(struct _reent* r, const char*, struct statvfs* out) {
        return statvfs(datafs::SD_ROOT, out) == 0 ? 0 : fail(r);
    }

    int data_ftruncate(struct _reent* r, void* fd, off_t length) {
        const Timed timed(CHANGE);
        settle(*static_cast<File*>(fd));
        forget_written(static_cast<File*>(fd)->fd, false);
        return ftruncate(static_cast<File*>(fd)->fd, length) == 0 ? 0 : fail(r);
    }

    int data_fsync(struct _reent* r, void* fd) {
        const Timed timed(SYNC);
        settle(*static_cast<File*>(fd));
        return fsync(static_cast<File*>(fd)->fd) == 0 ? 0 : fail(r);
    }

    const devoptab_t device = {
        .name = "data",
        .structSize = sizeof(File),
        .open_r = data_open,
        .close_r = data_close,
        .write_r = data_write,
        .read_r = data_read,
        .seek_r = data_seek,
        .fstat_r = data_fstat,
        .stat_r = data_stat,
        .link_r = nullptr,
        .unlink_r = data_unlink,
        .chdir_r = data_chdir,
        .rename_r = data_rename,
        .mkdir_r = data_mkdir,
        .dirStateSize = sizeof(Directory),
        .diropen_r = data_diropen,
        .dirreset_r = data_dirreset,
        .dirnext_r = data_dirnext,
        .dirclose_r = data_dirclose,
        .statvfs_r = data_statvfs,
        .ftruncate_r = data_ftruncate,
        .fsync_r = data_fsync,
        .deviceData = nullptr,
        .chmod_r = nullptr,
        .fchmod_r = nullptr,
        .rmdir_r = data_rmdir,
        .lstat_r = data_stat,
        .utimes_r = nullptr,
        .fpathconf_r = nullptr,
        .pathconf_r = nullptr,
        .symlink_r = nullptr,
        .readlink_r = nullptr,
    };

    // The game saves its settings by writing config.toml.tmp, removing config.toml and renaming the new file. Without
    // power between the last two only the new one was there, and the next start began with defaults: every setting, the
    // buttons and the song folders were gone. Such a file is complete, so it takes its place. Next to a config.toml it
    // is what a cut in the middle of the writing left, and goes: it must never take the place of one the player
    // deletes.
    void finish_saving_config() {
        const std::string saved = "/config.toml", unfinished = "/config.toml.tmp";
        if (!sd_may_have(unfinished)) {
            return;
        }
        // Asked of the card itself, not of the listing: which of the two goes depends on it.
        struct stat status;
        if (stat(on_sd(unfinished).c_str(), &status) != 0 || !S_ISREG(status.st_mode)) {
            return;
        }
        const bool empty = status.st_size == 0;
        if (stat(on_sd(saved).c_str(), &status) == 0) {
            if (S_ISREG(status.st_mode) && status.st_size > 0 && unlink(on_sd(unfinished).c_str()) == 0) {
                forget_sd_entry(unfinished);
                note("removed a config.toml.tmp that a save left unfinished");
            }
        } else if (errno == ENOENT && !empty && rename(on_sd(unfinished).c_str(), on_sd(saved).c_str()) == 0) {
            forget_sd_entry(unfinished);
            note_sd_entry(saved);
            note("config.toml was missing, its last save has been finished");
        }
    }

} // namespace

namespace datafs {

    bool mount() {
        // "sdmc:/3ds" itself is not this title's to create: every console that can install this has one.
        if (mkdir(SD_ROOT, 0777) != 0 && errno != EEXIST) {
            return false;
        }
        finish_saving_config();
        return AddDevice(&device) >= 0;
    }

    std::string in_build(std::string_view path) {
        const bool skin = skin_image_in_use && path.starts_with("/Skins") && (path.size() == 6 || path[6] == '/');
        return (skin ? "skin:" : "romfs:") + std::string(path);
    }

    void use_skin_image(bool mounted) {
        skin_image_in_use = mounted;
    }

    bool card_may_have(const char* path) {
        return sd_may_have(inside(path));
    }

    Counters counters() {
        return {sd_opens.load(), rom_opens.load(), sd_writes.load(),  lookups_skipped.load(),
                stats.load(),    dir_opens.load(), dir_entries.load()};
    }

} // namespace datafs
