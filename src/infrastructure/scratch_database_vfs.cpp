// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/scratch_database_vfs.hpp"

#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_job_gate.hpp"
#include "infrastructure/work_counters.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace seabass::infrastructure
{

namespace fs = std::filesystem;

namespace
{

// The folders, each as a key that ends in a slash. A path matches by its
// key's start, so "/tmp/a" never takes in "/tmp/ab".
struct Registry
{
    std::mutex lock;
    std::vector<std::string> keys;
};

Registry &registry()
{
    static Registry *const r = new Registry;
    return *r;
}

// Forward slashes, and on Windows one case: SQLite hands the xOpen a path
// in the platform's own spelling, after its xFullPathname.
std::string keyOf(std::string path)
{
#if defined(_WIN32)
    std::replace(path.begin(), path.end(), '\\', '/');
    std::transform(path.begin(), path.end(), path.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
#endif
    return path;
}

std::string folderKey(const fs::path &folder)
{
    std::string key = keyOf(pathToUtf8(folder));
    while (key.size() > 1 && key.back() == '/') {
        key.pop_back();
    }
    return key + '/';
}

// Both spellings of a folder: as given, and with its links resolved, which
// is how SQLite's unix xFullPathname spells it (a /tmp that is a link).
std::vector<std::string> keysFor(const fs::path &folder)
{
    std::vector<std::string> keys{folderKey(fs::absolute(folder))};
    std::error_code ec;
    const fs::path canonical = fs::weakly_canonical(folder, ec);
    if (!ec) {
        const std::string key = folderKey(canonical);
        if (key != keys.front()) {
            keys.push_back(key);
        }
    }
    return keys;
}

bool inRegisteredFolder(const char *name)
{
    if (name == nullptr) {
        return false;
    }
    const std::string key = keyOf(name);
    Registry &r = registry();
    const std::lock_guard<std::mutex> guard(r.lock);
    return std::any_of(r.keys.begin(), r.keys.end(), [&](const std::string &folder) {
        return key.size() > folder.size() && key.compare(0, folder.size(), folder) == 0;
    });
}

sqlite3_vfs *g_real = nullptr;
sqlite3_vfs g_vfs{};

// What the VFS opens: its own header, the default VFS's file after it.
struct File
{
    sqlite3_file base;
    sqlite3_file *real;
    bool scratch;
};
constexpr int HeaderBytes = static_cast<int>((sizeof(File) + alignof(std::max_align_t) - 1)
                                             / alignof(std::max_align_t) * alignof(std::max_align_t));

sqlite3_file *realOf(sqlite3_file *file)
{
    return reinterpret_cast<File *>(file)->real;
}

const sqlite3_io_methods *realMethodsOf(sqlite3_file *file)
{
    return realOf(file)->pMethods;
}

int fileClose(sqlite3_file *file)
{
    return realMethodsOf(file)->xClose(realOf(file));
}

int fileRead(sqlite3_file *file, void *buffer, int amount, sqlite3_int64 offset)
{
    return realMethodsOf(file)->xRead(realOf(file), buffer, amount, offset);
}

int fileWrite(sqlite3_file *file, const void *buffer, int amount, sqlite3_int64 offset)
{
    return realMethodsOf(file)->xWrite(realOf(file), buffer, amount, offset);
}

int fileTruncate(sqlite3_file *file, sqlite3_int64 size)
{
    return realMethodsOf(file)->xTruncate(realOf(file), size);
}

// The one thing this VFS changes. For a scratch copy, nothing: what is
// written stays in the computer's cache until the copy is read for the
// commit, which is all a scratch copy needs. The journal's folder flush
// (SQLite's unix VFS does it inside the journal's first xSync) goes with it.
int fileSync(sqlite3_file *file, int flags)
{
    if (reinterpret_cast<File *>(file)->scratch) {
        return SQLITE_OK;
    }
    WorkCounters::instance().noteSqliteSync();
    return realMethodsOf(file)->xSync(realOf(file), flags);
}

int fileSize(sqlite3_file *file, sqlite3_int64 *size)
{
    return realMethodsOf(file)->xFileSize(realOf(file), size);
}

int fileLock(sqlite3_file *file, int level)
{
    return realMethodsOf(file)->xLock(realOf(file), level);
}

int fileUnlock(sqlite3_file *file, int level)
{
    return realMethodsOf(file)->xUnlock(realOf(file), level);
}

int fileCheckReservedLock(sqlite3_file *file, int *out)
{
    return realMethodsOf(file)->xCheckReservedLock(realOf(file), out);
}

int fileControl(sqlite3_file *file, int op, void *arg)
{
    return realMethodsOf(file)->xFileControl(realOf(file), op, arg);
}

int fileSectorSize(sqlite3_file *file)
{
    return realMethodsOf(file)->xSectorSize(realOf(file));
}

int fileDeviceCharacteristics(sqlite3_file *file)
{
    return realMethodsOf(file)->xDeviceCharacteristics(realOf(file));
}

int fileShmMap(sqlite3_file *file, int region, int size, int extend, void volatile **out)
{
    const sqlite3_io_methods *m = realMethodsOf(file);
    return m->iVersion >= 2 && m->xShmMap ? m->xShmMap(realOf(file), region, size, extend, out) : SQLITE_IOERR;
}

int fileShmLock(sqlite3_file *file, int offset, int n, int flags)
{
    const sqlite3_io_methods *m = realMethodsOf(file);
    return m->iVersion >= 2 && m->xShmLock ? m->xShmLock(realOf(file), offset, n, flags) : SQLITE_IOERR;
}

void fileShmBarrier(sqlite3_file *file)
{
    const sqlite3_io_methods *m = realMethodsOf(file);
    if (m->iVersion >= 2 && m->xShmBarrier) {
        m->xShmBarrier(realOf(file));
    }
}

int fileShmUnmap(sqlite3_file *file, int deleteFlag)
{
    const sqlite3_io_methods *m = realMethodsOf(file);
    return m->iVersion >= 2 && m->xShmUnmap ? m->xShmUnmap(realOf(file), deleteFlag) : SQLITE_OK;
}

int fileFetch(sqlite3_file *file, sqlite3_int64 offset, int amount, void **out)
{
    const sqlite3_io_methods *m = realMethodsOf(file);
    if (m->iVersion >= 3 && m->xFetch) {
        return m->xFetch(realOf(file), offset, amount, out);
    }
    *out = nullptr;
    return SQLITE_OK;
}

int fileUnfetch(sqlite3_file *file, sqlite3_int64 offset, void *page)
{
    const sqlite3_io_methods *m = realMethodsOf(file);
    return m->iVersion >= 3 && m->xUnfetch ? m->xUnfetch(realOf(file), offset, page) : SQLITE_OK;
}

// One table per version of the methods, so a file claims no more than the
// real one it wraps: SQLite asks for shared memory or memory mapping only
// where iVersion says they are there.
const sqlite3_io_methods g_methodsV1 = {
    1,
    fileClose,
    fileRead,
    fileWrite,
    fileTruncate,
    fileSync,
    fileSize,
    fileLock,
    fileUnlock,
    fileCheckReservedLock,
    fileControl,
    fileSectorSize,
    fileDeviceCharacteristics,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
};

const sqlite3_io_methods g_methodsV2 = {
    2,
    fileClose,
    fileRead,
    fileWrite,
    fileTruncate,
    fileSync,
    fileSize,
    fileLock,
    fileUnlock,
    fileCheckReservedLock,
    fileControl,
    fileSectorSize,
    fileDeviceCharacteristics,
    fileShmMap,
    fileShmLock,
    fileShmBarrier,
    fileShmUnmap,
    nullptr,
    nullptr,
};

const sqlite3_io_methods g_methodsV3 = {
    3,
    fileClose,
    fileRead,
    fileWrite,
    fileTruncate,
    fileSync,
    fileSize,
    fileLock,
    fileUnlock,
    fileCheckReservedLock,
    fileControl,
    fileSectorSize,
    fileDeviceCharacteristics,
    fileShmMap,
    fileShmLock,
    fileShmBarrier,
    fileShmUnmap,
    fileFetch,
    fileUnfetch,
};

const sqlite3_io_methods *methodsLike(const sqlite3_io_methods *real)
{
    if (real->iVersion >= 3) {
        return &g_methodsV3;
    }
    return real->iVersion == 2 ? &g_methodsV2 : &g_methodsV1;
}

int vfsOpen(sqlite3_vfs *, const char *name, sqlite3_file *file, int flags, int *outFlags)
{
    File *own = reinterpret_cast<File *>(file);
    own->base.pMethods = nullptr;
    // Not a database opened for writing on a stick a backup or a restore
    // has (#402): whoever opens it, Seabass's own Engine writers, an
    // ATTACH, or libdjinterop (whose open hook has said why already). A
    // read-only open, a journal or a temporary file goes on as before, and
    // so does the job's own last step (StickJobGate::OwnWrites).
    if (name != nullptr && (flags & SQLITE_OPEN_MAIN_DB) != 0 && (flags & SQLITE_OPEN_READWRITE) != 0
        && StickJobGate::instance().writeRefused(pathFromUtf8(name))) {
        return SQLITE_CANTOPEN;
    }
    own->real = reinterpret_cast<sqlite3_file *>(reinterpret_cast<char *>(file) + HeaderBytes);
    own->scratch = inRegisteredFolder(name);
    const int rc = g_real->xOpen(g_real, name, own->real, flags, outFlags);
    // A file the default VFS left methods on is closed through them, even
    // after a failed open; one it left none on is never touched again.
    if (own->real->pMethods != nullptr) {
        own->base.pMethods = methodsLike(own->real->pMethods);
    }
    return rc;
}

int vfsDelete(sqlite3_vfs *, const char *name, int syncDir)
{
    // A journal deleted at a commit is a folder flush on unix: not for a
    // scratch copy's.
    if (syncDir != 0 && inRegisteredFolder(name)) {
        syncDir = 0;
    }
    return g_real->xDelete(g_real, name, syncDir);
}

int vfsAccess(sqlite3_vfs *, const char *name, int flags, int *out)
{
    return g_real->xAccess(g_real, name, flags, out);
}

int vfsFullPathname(sqlite3_vfs *, const char *name, int size, char *out)
{
    return g_real->xFullPathname(g_real, name, size, out);
}

void *vfsDlOpen(sqlite3_vfs *, const char *name)
{
    return g_real->xDlOpen ? g_real->xDlOpen(g_real, name) : nullptr;
}

void vfsDlError(sqlite3_vfs *, int size, char *out)
{
    if (g_real->xDlError) {
        g_real->xDlError(g_real, size, out);
    } else if (size > 0) {
        out[0] = '\0';
    }
}

void (*vfsDlSym(sqlite3_vfs *, void *handle, const char *symbol))(void)
{
    return g_real->xDlSym ? g_real->xDlSym(g_real, handle, symbol) : nullptr;
}

void vfsDlClose(sqlite3_vfs *, void *handle)
{
    if (g_real->xDlClose) {
        g_real->xDlClose(g_real, handle);
    }
}

int vfsRandomness(sqlite3_vfs *, int size, char *out)
{
    return g_real->xRandomness(g_real, size, out);
}

int vfsSleep(sqlite3_vfs *, int microseconds)
{
    return g_real->xSleep(g_real, microseconds);
}

int vfsCurrentTime(sqlite3_vfs *, double *out)
{
    return g_real->xCurrentTime(g_real, out);
}

int vfsGetLastError(sqlite3_vfs *, int size, char *out)
{
    return g_real->xGetLastError ? g_real->xGetLastError(g_real, size, out) : 0;
}

int vfsCurrentTimeInt64(sqlite3_vfs *, sqlite3_int64 *out)
{
    return g_real->xCurrentTimeInt64(g_real, out);
}

int vfsSetSystemCall(sqlite3_vfs *, const char *name, sqlite3_syscall_ptr call)
{
    return g_real->xSetSystemCall ? g_real->xSetSystemCall(g_real, name, call) : SQLITE_NOTFOUND;
}

sqlite3_syscall_ptr vfsGetSystemCall(sqlite3_vfs *, const char *name)
{
    return g_real->xGetSystemCall ? g_real->xGetSystemCall(g_real, name) : nullptr;
}

const char *vfsNextSystemCall(sqlite3_vfs *, const char *name)
{
    return g_real->xNextSystemCall ? g_real->xNextSystemCall(g_real, name) : nullptr;
}

void install()
{
    static std::once_flag once;
    std::call_once(once, [] {
        if (sqlite3_initialize() != SQLITE_OK) {
            throw std::runtime_error("could not start SQLite");
        }
        g_real = sqlite3_vfs_find(nullptr);
        if (g_real == nullptr) {
            throw std::runtime_error("SQLite has no default VFS");
        }
        g_vfs.iVersion = std::min(g_real->iVersion, 3);
        g_vfs.szOsFile = HeaderBytes + g_real->szOsFile;
        g_vfs.mxPathname = g_real->mxPathname;
        g_vfs.zName = "seabass-scratch";
        g_vfs.pAppData = nullptr;
        g_vfs.xOpen = vfsOpen;
        g_vfs.xDelete = vfsDelete;
        g_vfs.xAccess = vfsAccess;
        g_vfs.xFullPathname = vfsFullPathname;
        g_vfs.xDlOpen = vfsDlOpen;
        g_vfs.xDlError = vfsDlError;
        g_vfs.xDlSym = vfsDlSym;
        g_vfs.xDlClose = vfsDlClose;
        g_vfs.xRandomness = vfsRandomness;
        g_vfs.xSleep = vfsSleep;
        g_vfs.xCurrentTime = vfsCurrentTime;
        g_vfs.xGetLastError = vfsGetLastError;
        if (g_vfs.iVersion >= 2) {
            g_vfs.xCurrentTimeInt64 = vfsCurrentTimeInt64;
        }
        if (g_vfs.iVersion >= 3) {
            g_vfs.xSetSystemCall = vfsSetSystemCall;
            g_vfs.xGetSystemCall = vfsGetSystemCall;
            g_vfs.xNextSystemCall = vfsNextSystemCall;
        }
        if (sqlite3_vfs_register(&g_vfs, 1) != SQLITE_OK) {
            throw std::runtime_error("could not register the scratch database VFS");
        }
    });
}

}  // namespace

void installScratchDatabaseVfs()
{
    install();
}

bool isInScratchDatabaseFolder(const fs::path &file)
{
    return inRegisteredFolder(pathToUtf8(file).c_str());
}

ScratchDatabaseFolder::ScratchDatabaseFolder(const fs::path &folder)
    : m_keys(keysFor(folder))
{
    install();
    Registry &r = registry();
    const std::lock_guard<std::mutex> guard(r.lock);
    r.keys.insert(r.keys.end(), m_keys.begin(), m_keys.end());
}

ScratchDatabaseFolder::~ScratchDatabaseFolder()
{
    Registry &r = registry();
    const std::lock_guard<std::mutex> guard(r.lock);
    // One of each: two sessions may have registered the same folder.
    for (const std::string &key : m_keys) {
        if (auto it = std::find(r.keys.begin(), r.keys.end(), key); it != r.keys.end()) {
            r.keys.erase(it);
        }
    }
}

}  // namespace seabass::infrastructure
