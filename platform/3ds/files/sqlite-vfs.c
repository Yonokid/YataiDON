// SQLite's Unix layer expects "/"-rooted paths and Unix file semantics. On the 3DS the game's files sit on a
// device ("data:/..."), stat() of a file that is open for writing can be refused, and a read past the end of a
// file is an error instead of a short read. Same approach as platform/switch/sqlite-vfs.c.
#include "sqlite-vfs.h"

#include <3ds.h>
#include <errno.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static sqlite3_vfs device_vfs;
static sqlite3_vfs* unix_vfs;
static int (*original_open)(const char*, int, int);
static int (*original_close)(int);
static int (*original_stat)(const char*, struct stat*);
static int (*original_fstat)(int, struct stat*);
static ssize_t (*original_read)(int, void*, size_t);
static LightLock files_lock;
typedef struct OpenFile {
    int fd;
    struct OpenFile* next;
    char path[];
} OpenFile;
static OpenFile* open_files;
// The journal stays on the card between transactions with its first byte zeroed, which says that there is nothing to
// roll back. SQLite wants to see that byte before every transaction, a read of one row too: the file is looked for,
// opened, read and closed. The one this process has just closed like that is known here, and SQLite is told that there
// is none, which means the same to it. Forgotten as soon as any file is opened, so a new connection always looks at the
// card, and so does a new start after the power went.
static char empty_journal[512]; // its path, under files_lock; "": none

static int device_open(const char* path, int flags, int mode) {
    OpenFile* file = malloc(sizeof(*file) + strlen(path) + 1);
    if (!file) {
        errno = ENOMEM;
        return -1;
    }
    int fd = original_open(path, flags, mode);
    if (fd < 0) {
        free(file);
        return fd;
    }
    file->fd = fd;
    memcpy(file->path, path, strlen(path) + 1);
    LightLock_Lock(&files_lock);
    file->next = open_files;
    open_files = file;
    LightLock_Unlock(&files_lock);
    return fd;
}

static int device_close(int fd) {
    LightLock_Lock(&files_lock);
    for (OpenFile** link = &open_files; *link; link = &(*link)->next) {
        if ((*link)->fd == fd) {
            OpenFile* file = *link;
            *link = file->next;
            free(file);
            break;
        }
    }
    int result = original_close(fd);
    LightLock_Unlock(&files_lock);
    return result;
}

static int device_stat(const char* path, struct stat* status) {
    // stat() opens the file a second time, which the system can refuse while SQLite holds it for writing.
    LightLock_Lock(&files_lock);
    for (OpenFile* file = open_files; file; file = file->next) {
        if (strcmp(file->path, path) == 0) {
            int result = original_fstat(file->fd, status);
            LightLock_Unlock(&files_lock);
            return result;
        }
    }
    LightLock_Unlock(&files_lock);
    return original_stat(path, status);
}

// SQLite expects a short read at the end of a file, including from a database it has just created.
static ssize_t device_read(int fd, void* buffer, size_t count) {
    struct stat status;
    off_t offset = lseek(fd, 0, SEEK_CUR);
    if (offset < 0 || fstat(fd, &status) != 0) {
        return -1;
    }
    if (S_ISREG(status.st_mode)) {
        off_t remaining = offset >= status.st_size ? 0 : status.st_size - offset;
        if ((size_t)remaining < count) {
            count = (size_t)remaining;
        }
    }
    return count ? original_read(fd, buffer, count) : 0;
}

static const char* without_device(const char* path) {
    const char* colon = strchr(path, ':');
    const char* slash = strchr(path, '/');
    return colon && (!slash || colon < slash) ? colon + 1 : path;
}

static int device_full_path(sqlite3_vfs* vfs, const char* name, int size, char* out) {
    (void)vfs;
    char cwd[1024];
    char absolute[1024];
    const char* path = without_device(name);
    if (path[0] != '/') {
        if (!getcwd(cwd, sizeof(cwd))) {
            return SQLITE_CANTOPEN;
        }
        const char* directory = without_device(cwd);
        int length = snprintf(absolute, sizeof(absolute), "%s/%s", strcmp(directory, "/") == 0 ? "" : directory, path);
        if (length < 0 || (size_t)length >= sizeof(absolute)) {
            return SQLITE_CANTOPEN;
        }
        path = absolute;
    }
    // The Unix normaliser would turn "data:" into a folder name. A device-free absolute path resolves on the
    // current device, which is the game's data device.
    return unix_vfs->xFullPathname(unix_vfs, path, size, out);
}

// SQLite writes its rollback journal in pieces, three for each page (number, content, checksum), and the console's
// card takes about 8 ms for every write however small: about 125 of the 170 ms a score took to save. Pieces that
// follow each other are gathered here and written as one. Nothing is held back past the point where SQLite needs it
// on the card: every other call on the journal, the sync before the database is touched and the one that ends the
// transaction above all, writes the gathered pieces first. Losing power before that sync loses what it lost before.
enum {
    JOURNAL_BUFFER = 32 * 1024
};
typedef struct JournalFile {
    sqlite3_file base;
    int failed; // a gathered write did not reach the card: nothing more is written, SQLite rolls back
    int zeroed; // the first byte is known to be zero, and nothing has failed since (empty_journal)
    const char* path;
    int size;
    sqlite3_int64 offset;
    unsigned char* pieces;            // NULL: no memory, every write goes straight to the card
    _Alignas(8) unsigned char file[]; // the Unix layer's own
} JournalFile;

static sqlite3_file* journal_real(sqlite3_file* file) {
    return (sqlite3_file*)((JournalFile*)file)->file;
}

static int journal_flush(sqlite3_file* file) {
    JournalFile* journal = (JournalFile*)file;
    if (!journal->failed && journal->size > 0) {
        sqlite3_file* real = journal_real(file);
        journal->failed = real->pMethods->xWrite(real, journal->pieces, journal->size, journal->offset);
        journal->size = 0;
    }
    if (journal->failed) {
        journal->zeroed = 0;
    }
    return journal->failed;
}

static int journal_write(sqlite3_file* file, const void* data, int size, sqlite3_int64 offset) {
    JournalFile* journal = (JournalFile*)file;
    if (journal->size > 0 && (offset != journal->offset + journal->size || size > JOURNAL_BUFFER - journal->size)) {
        journal_flush(file);
    }
    if (journal->failed) {
        return journal->failed;
    }
    if (offset == 0 && size > 0) {
        journal->zeroed = *(const unsigned char*)data == 0;
    }
    if (!journal->pieces || size > JOURNAL_BUFFER) {
        sqlite3_file* real = journal_real(file);
        const int result = real->pMethods->xWrite(real, data, size, offset);
        if (result != SQLITE_OK) {
            journal->zeroed = 0;
        }
        return result;
    }
    if (journal->size == 0) {
        journal->offset = offset;
    }
    memcpy(journal->pieces + journal->size, data, (size_t)size);
    journal->size += size;
    return SQLITE_OK;
}

static int journal_close(sqlite3_file* file) {
    JournalFile* journal = (JournalFile*)file;
    sqlite3_file* real = journal_real(file);
    int written = journal_flush(file);
    int closed = real->pMethods->xClose(real);
    free(journal->pieces);
    journal->pieces = NULL;
    file->pMethods = NULL;
    if (written == SQLITE_OK && closed == SQLITE_OK && journal->zeroed &&
        strlen(journal->path) < sizeof(empty_journal)) {
        LightLock_Lock(&files_lock);
        strcpy(empty_journal, journal->path);
        LightLock_Unlock(&files_lock);
    }
    return written != SQLITE_OK ? written : closed;
}

static int journal_read(sqlite3_file* file, void* data, int size, sqlite3_int64 offset) {
    int result = journal_flush(file);
    sqlite3_file* real = journal_real(file);
    if (result == SQLITE_OK) {
        result = real->pMethods->xRead(real, data, size, offset);
    }
    if (result != SQLITE_OK) {
        ((JournalFile*)file)->zeroed = 0;
    } else if (offset == 0 && size > 0) {
        ((JournalFile*)file)->zeroed = *(const unsigned char*)data == 0;
    }
    return result;
}

static int journal_truncate(sqlite3_file* file, sqlite3_int64 size) {
    int result = journal_flush(file);
    sqlite3_file* real = journal_real(file);
    if (result == SQLITE_OK) {
        result = real->pMethods->xTruncate(real, size);
    }
    if (result != SQLITE_OK) {
        ((JournalFile*)file)->zeroed = 0;
    }
    return result;
}

static int journal_sync(sqlite3_file* file, int flags) {
    int result = journal_flush(file);
    sqlite3_file* real = journal_real(file);
    if (result == SQLITE_OK) {
        result = real->pMethods->xSync(real, flags);
    }
    if (result != SQLITE_OK) {
        ((JournalFile*)file)->zeroed = 0;
    }
    return result;
}

static int journal_size(sqlite3_file* file, sqlite3_int64* size) {
    int result = journal_flush(file);
    sqlite3_file* real = journal_real(file);
    return result != SQLITE_OK ? result : real->pMethods->xFileSize(real, size);
}

static int journal_lock(sqlite3_file* file, int level) {
    sqlite3_file* real = journal_real(file);
    return real->pMethods->xLock(real, level);
}

static int journal_unlock(sqlite3_file* file, int level) {
    sqlite3_file* real = journal_real(file);
    return real->pMethods->xUnlock(real, level);
}

static int journal_check_lock(sqlite3_file* file, int* reserved) {
    sqlite3_file* real = journal_real(file);
    return real->pMethods->xCheckReservedLock(real, reserved);
}

static int journal_control(sqlite3_file* file, int op, void* argument) {
    sqlite3_file* real = journal_real(file);
    return real->pMethods->xFileControl(real, op, argument);
}

static int journal_sector_size(sqlite3_file* file) {
    sqlite3_file* real = journal_real(file);
    return real->pMethods->xSectorSize(real);
}

static int journal_characteristics(sqlite3_file* file) {
    sqlite3_file* real = journal_real(file);
    return real->pMethods->xDeviceCharacteristics(real);
}

static const sqlite3_io_methods journal_methods = {
    .iVersion = 1,
    .xClose = journal_close,
    .xRead = journal_read,
    .xWrite = journal_write,
    .xTruncate = journal_truncate,
    .xSync = journal_sync,
    .xFileSize = journal_size,
    .xLock = journal_lock,
    .xUnlock = journal_unlock,
    .xCheckReservedLock = journal_check_lock,
    .xFileControl = journal_control,
    .xSectorSize = journal_sector_size,
    .xDeviceCharacteristics = journal_characteristics,
};

static int device_xopen(sqlite3_vfs* vfs, sqlite3_filename name, sqlite3_file* file, int flags, int* out_flags) {
    LightLock_Lock(&files_lock);
    empty_journal[0] = '\0';
    LightLock_Unlock(&files_lock);
    if (!(flags & SQLITE_OPEN_MAIN_JOURNAL)) {
        return unix_vfs->xOpen(vfs, name, file, flags, out_flags);
    }
    JournalFile* journal = (JournalFile*)file;
    memset(journal, 0, sizeof(*journal));
    sqlite3_file* real = journal_real(file);
    real->pMethods = NULL;
    int result = unix_vfs->xOpen(vfs, name, real, flags, out_flags);
    if (result != SQLITE_OK) {
        if (real->pMethods) {
            real->pMethods->xClose(real);
        }
        return result;
    }
    journal->pieces = malloc(JOURNAL_BUFFER);
    journal->path = name; // SQLite keeps it until the file is closed
    file->pMethods = &journal_methods;
    return SQLITE_OK;
}

static int device_access(sqlite3_vfs* vfs, const char* path, int flags, int* answer) {
    if (flags == SQLITE_ACCESS_EXISTS && path) {
        LightLock_Lock(&files_lock);
        const int known = strcmp(path, empty_journal) == 0;
        LightLock_Unlock(&files_lock);
        if (known) {
            *answer = 0;
            return SQLITE_OK;
        }
    }
    return unix_vfs->xAccess(vfs, path, flags, answer);
}

// Every new connection keeps its journal file between transactions: on the console's card creating and deleting a
// file costs about half a second each time.
static int persistent_journal(sqlite3* db, char** error, const sqlite3_api_routines* api) {
    (void)error;
    (void)api;
    sqlite3_exec(db, "PRAGMA journal_mode=PERSIST;", NULL, NULL, NULL);
    return SQLITE_OK;
}

int yataidon_3ds_sqlite_initialize(void) {
    if (unix_vfs) {
        return SQLITE_OK;
    }
    int result = sqlite3_initialize();
    if (result != SQLITE_OK) {
        return result;
    }
    LightLock_Init(&files_lock);
    // No file locks: "unix-dotfile" creates and removes a folder on the card for every access, about 0.3 s each. The
    // game opens the score database through one connection, and nothing else opens it.
    unix_vfs = sqlite3_vfs_find("unix-none");
    if (!unix_vfs) {
        return SQLITE_NOTFOUND;
    }
    original_open = (int (*)(const char*, int, int))unix_vfs->xGetSystemCall(unix_vfs, "open");
    original_close = (int (*)(int))unix_vfs->xGetSystemCall(unix_vfs, "close");
    original_stat = (int (*)(const char*, struct stat*))unix_vfs->xGetSystemCall(unix_vfs, "stat");
    original_fstat = (int (*)(int, struct stat*))unix_vfs->xGetSystemCall(unix_vfs, "fstat");
    original_read = (ssize_t (*)(int, void*, size_t))unix_vfs->xGetSystemCall(unix_vfs, "read");
    if (!original_open || !original_close || !original_stat || !original_fstat || !original_read) {
        unix_vfs = NULL;
        return SQLITE_NOTFOUND;
    }
    unix_vfs->xSetSystemCall(unix_vfs, "open", (sqlite3_syscall_ptr)device_open);
    unix_vfs->xSetSystemCall(unix_vfs, "close", (sqlite3_syscall_ptr)device_close);
    unix_vfs->xSetSystemCall(unix_vfs, "stat", (sqlite3_syscall_ptr)device_stat);
    unix_vfs->xSetSystemCall(unix_vfs, "read", (sqlite3_syscall_ptr)device_read);
    device_vfs = *unix_vfs;
    device_vfs.pNext = NULL;
    device_vfs.zName = "3ds-device";
    device_vfs.xFullPathname = device_full_path;
    device_vfs.xOpen = device_xopen;
    device_vfs.xAccess = device_access;
    device_vfs.szOsFile = (int)sizeof(JournalFile) + unix_vfs->szOsFile;
    result = sqlite3_vfs_register(&device_vfs, 1);
    if (result == SQLITE_OK) {
        result = sqlite3_auto_extension((void (*)(void))persistent_journal);
    }
    return result;
}
