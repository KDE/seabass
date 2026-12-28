// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/onelibrary_settle.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_job_gate.hpp"
#include "infrastructure/work_counters.hpp"

#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace seabass::infrastructure::onelibrary
{

namespace
{

using OpenV2Fn = int (*)(const char *, sqlite3 **, int, const char *);
using CloseFn = int (*)(sqlite3 *);
using ExecFn = int (*)(sqlite3 *, const char *, void *, void *, char **);
using PrepareV2Fn = int (*)(sqlite3 *, const char *, int, sqlite3_stmt **, const char **);
using StepFn = int (*)(sqlite3_stmt *);
using FinalizeFn = int (*)(sqlite3_stmt *);
using BindInt64Fn = int (*)(sqlite3_stmt *, int, int64_t);
using BindTextFn = int (*)(sqlite3_stmt *, int, const char *, int, void (*)(void *));
using BindNullFn = int (*)(sqlite3_stmt *, int);
using ColumnInt64Fn = int64_t (*)(sqlite3_stmt *, int);
using ColumnTextFn = const unsigned char *(*)(sqlite3_stmt *, int);
using ColumnTypeFn = int (*)(sqlite3_stmt *, int);
using ErrmsgFn = const char *(*)(sqlite3 *);
using ExtendedErrcodeFn = int (*)(sqlite3 *);
using BusyTimeoutFn = int (*)(sqlite3 *, int);
using InitializeFn = int (*)();
using DbConfigFn = int (*)(sqlite3 *, int, ...);

// SQLite's own convention for "the string is only valid for the duration
// of this call -- make your own copy" (as opposed to SQLITE_STATIC).
void *const SqliteTransient = reinterpret_cast<void *>(-1);

#ifdef _WIN32
// MSYS2's name first, then the one the Craft build ships
// (craft-blueprint/libs/sqlcipher4).
std::vector<const char *> candidateNames()
{
    return {"libsqlcipher-0.dll", "libsqlcipher.dll"};
}
void *openLibrary(const char *name)
{
    return LoadLibraryA(name);  // narrow-ok: a DLL name from candidateNames(), ASCII by construction
}
void *resolveSymbol(void *mod, const char *name)
{
    return reinterpret_cast<void *>(GetProcAddress(static_cast<HMODULE>(mod), name));
}
void unloadLibrary(void *mod)
{
    FreeLibrary(static_cast<HMODULE>(mod));
}
// MSYS2's SQLCipher loses thread-storage slots of the process each time it
// is started and unloaded (4 of about 1070), and once they are gone it
// does not start again: measured at load 269. So the library that
// qualified stays for as long as the process runs.
void keepLibrary(void *mod)
{
    HMODULE pinned = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                       static_cast<LPCWSTR>(mod), &pinned);
}
const char *libraryNotFoundHint()
{
    return "could not load libsqlcipher-0.dll or libsqlcipher.dll: is the mingw-w64-ucrt-x86_64-sqlcipher "
           "package's DLL (or Craft's) on PATH or next to the executable?";
}
#elif defined(__APPLE__)
// The copy a packaged Seabass.app carries in Contents/Frameworks first
// (nothing links it, so no rpath points there), then the bare names for
// the dyld search path, then Homebrew's prefix (Apple Silicon, then
// Intel), which is not on that path.
std::vector<const char *> candidateNames()
{
    return {"@executable_path/../Frameworks/libsqlcipher.0.dylib", "libsqlcipher.0.dylib", "libsqlcipher.dylib",
            "/opt/homebrew/opt/sqlcipher/lib/libsqlcipher.0.dylib",
            "/usr/local/opt/sqlcipher/lib/libsqlcipher.0.dylib"};
}
void *openLibrary(const char *name)
{
    return dlopen(name, RTLD_NOW);
}
void *resolveSymbol(void *mod, const char *name)
{
    return dlsym(mod, name);
}
void unloadLibrary(void *mod)
{
    dlclose(mod);
}
const char *libraryNotFoundHint()
{
    return "could not load libsqlcipher.0.dylib: is Homebrew's sqlcipher package installed "
           "(brew install sqlcipher)?";
}
#else
// Distros disagree on the installed soname (Debian's libsqlcipher1 package
// ships "libsqlcipher.so.1", Ubuntu 26.04's libsqlcipher2 "libsqlcipher.so.2";
// other packagings, and the AppImage, use ".so.0"; the unversioned
// "libsqlcipher.so" symlink only exists if the *-dev package is installed)
// -- try each in turn rather than hard-coding one. A system upgraded across
// Debian releases can hold libsqlcipher0 (3.x) beside a 4.x one, which is
// why a too-old one does not end the search. The dev symlink is what CI's
// images have, so a soname missing from this list passes every test there
// and fails on a user's machine: 0.7.11's Linux tarball could not read a
// OneLibrary on a stock Ubuntu 26.04 for exactly that reason.
std::vector<const char *> candidateNames()
{
    return {"libsqlcipher.so.0", "libsqlcipher.so.1", "libsqlcipher.so.2", "libsqlcipher.so"};
}
// RTLD_DEEPBIND: SQLCipher's calls to its own sqlite3_* functions must
// reach its own code. Seabass also links plain SQLite, which exports
// every one of those names, and on ELF the copy loaded first wins by
// default: with the SQLCipher Craft builds for the AppImage (no
// -Bsymbolic), 433 of its internal calls went to plain SQLite, the codec
// ran half set up, and the first encrypted OneLibrary crashed on a NULL
// function pointer. The distributions' packages happen to be built so
// that it does not matter, which is why an installed Seabass never saw
// it. glibc only (musl has no DEEPBIND and resolves differently), and not
// under AddressSanitizer or ThreadSanitizer, which refuse DEEPBIND
// libraries outright (the process dies at the dlopen).
#if defined(RTLD_DEEPBIND) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
constexpr int SqlCipherOpenFlags = RTLD_NOW | RTLD_LOCAL | RTLD_DEEPBIND;
#else
constexpr int SqlCipherOpenFlags = RTLD_NOW | RTLD_LOCAL;
#endif
void *openLibrary(const char *name)
{
    return dlopen(name, SqlCipherOpenFlags);
}
void *resolveSymbol(void *mod, const char *name)
{
    return dlsym(mod, name);
}
void unloadLibrary(void *mod)
{
    dlclose(mod);
}
const char *libraryNotFoundHint()
{
    return "could not load libsqlcipher (tried libsqlcipher.so.0/.so.1/.so.2/.so): is your distribution's "
           "SQLCipher runtime package installed (libsqlcipher2 on Ubuntu 26.04, libsqlcipher1 on Debian 13)?";
}
#endif

template<typename Fn>
Fn resolve(void *mod, const char *name)
{
    auto fn = reinterpret_cast<Fn>(resolveSymbol(mod, name));
    if (!fn) {
        throw std::runtime_error(std::string("libsqlcipher is missing expected symbol: ") + name);
    }
    return fn;
}

// The result code to carry off a failed call: the connection's extended
// code when it reports one of the same family (extended codes keep the
// primary code in their low byte), else the code the call returned.
int resultCode(const SqlCipherLibrary &lib, sqlite3 *db, int rc)
{
    if (db) {
        const int extended = lib.extendedErrcode(db);
        if (extended != SQLITE_OK && (extended & 0xff) == (rc & 0xff)) {
            return extended;
        }
    }
    return rc;
}

}  // namespace

struct SqlCipherLibrary::Fns
{
    OpenV2Fn open;
    CloseFn close;
    ExecFn exec;
    PrepareV2Fn prepare;
    StepFn step;
    FinalizeFn finalize;
    BindInt64Fn bindInt64;
    BindTextFn bindText;
    BindNullFn bindNull;
    ColumnInt64Fn columnInt64;
    ColumnTextFn columnText;
    ColumnTypeFn columnType;
    ErrmsgFn errmsg;
    ExtendedErrcodeFn extendedErrcode;
    BusyTimeoutFn busyTimeout;
    InitializeFn initialize;
    DbConfigFn dbConfig;
};

namespace
{
// One at a time through loading the library, starting it and unloading it.
//
// SQLCipher sets itself up (its mutexes, its heap, its crypto provider) in
// a hook that SQLite's sqlite3_initialize() runs AFTER it has marked
// itself initialised and let go of its own lock. A second thread arriving
// in that moment is told the library is ready, opens a database, gives its
// key and is refused ("An error occurred with PRAGMA key or rekey"),
// because SQLCipher is not done. And it happens again and again, not once
// a process: every read loads the library for itself and unloads it when
// done, the last one out shuts SQLCipher down, and the next two reads to
// start together meet a library that has to start again. Seen as one read
// of eight refused in onelibrary_reads_together_test on SQLCipher 4.19;
// SQLCipher 4.5, which starts inside the key call under its own lock, has
// no such moment.
//
// So nothing leaves the constructor before sqlite3_initialize() has
// returned in it, hook and all, and no unload runs beside another
// thread's start.
std::mutex &libraryStartLock()
{
    static std::mutex lock;
    return lock;
}
}  // namespace

SqlCipherLibrary::SqlCipherLibrary()
{
    const std::lock_guard<std::mutex> oneAtATime(libraryStartLock());
    // The first candidate that loads, has every symbol and is SQLCipher 4
    // or newer. One that falls short is closed and the next tried, so an
    // old copy earlier on the list cannot hide a good one after it; when
    // none qualifies the error names the most useful reason.
    std::string tooOld;
    std::string missingSymbol;
    for (const char *name : candidateNames()) {
        void *mod = openLibrary(name);
        if (!mod) {
            continue;
        }
        m_module = mod;
        try {
            m_fns = new Fns{
                resolve<OpenV2Fn>(mod, "sqlite3_open_v2"),
                resolve<CloseFn>(mod, "sqlite3_close"),
                resolve<ExecFn>(mod, "sqlite3_exec"),
                resolve<PrepareV2Fn>(mod, "sqlite3_prepare_v2"),
                resolve<StepFn>(mod, "sqlite3_step"),
                resolve<FinalizeFn>(mod, "sqlite3_finalize"),
                resolve<BindInt64Fn>(mod, "sqlite3_bind_int64"),
                resolve<BindTextFn>(mod, "sqlite3_bind_text"),
                resolve<BindNullFn>(mod, "sqlite3_bind_null"),
                resolve<ColumnInt64Fn>(mod, "sqlite3_column_int64"),
                resolve<ColumnTextFn>(mod, "sqlite3_column_text"),
                resolve<ColumnTypeFn>(mod, "sqlite3_column_type"),
                resolve<ErrmsgFn>(mod, "sqlite3_errmsg"),
                resolve<ExtendedErrcodeFn>(mod, "sqlite3_extended_errcode"),
                resolve<BusyTimeoutFn>(mod, "sqlite3_busy_timeout"),
                resolve<InitializeFn>(mod, "sqlite3_initialize"),
                // Optional: without it only noCheckpointOnClose() fails,
                // not all of OneLibrary (#514).
                reinterpret_cast<DbConfigFn>(resolveSymbol(mod, "sqlite3_db_config")),
            };
        } catch (const std::exception &e) {
            missingSymbol = e.what();
            unloadLibrary(mod);
            m_module = nullptr;
            continue;
        }
        // Started here, by name, and not left to the first connection:
        // see libraryStartLock(). A library that is started already
        // answers at once.
        std::string versionProblem;
        if (const int started = m_fns->initialize(); started != SQLITE_OK) {
            versionProblem = "the SQLCipher library found could not be started (sqlite3_initialize: "
                             + std::to_string(started) + ")";
        } else {
            versionProblem = cipherVersionProblem(4);
        }
        if (versionProblem.empty()) {
#ifdef _WIN32
            keepLibrary(mod);
#endif
            return;
        }
        tooOld = versionProblem;
        delete m_fns;
        m_fns = nullptr;
        unloadLibrary(mod);
        m_module = nullptr;
    }
    if (!tooOld.empty()) {
        throw std::runtime_error(tooOld);
    }
    if (!missingSymbol.empty()) {
        throw std::runtime_error(missingSymbol);
    }
    throw std::runtime_error(libraryNotFoundHint());
}

// rekordbox writes exportLibrary.db in SQLCipher 4's format, which an
// older SQLCipher cannot decrypt: it reports "file is not a database",
// which reads like a damaged stick. Craft's libs/sqlcipher is 3.4.2, and a
// build that bundled it shipped exactly that. Asked of the library
// itself, on a throwaway in-memory database, so the message names the
// real cause. Empty when the library is new enough.
std::string SqlCipherLibrary::cipherVersionProblem(int major) const
{
    sqlite3 *db = nullptr;
    std::string version;
    if (open(":memory:", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE) == SQLITE_OK) {
        sqlite3_stmt *stmt = nullptr;
        if (prepare(db, "PRAGMA cipher_version;", &stmt) == SQLITE_OK && stmt) {
            if (step(stmt) == SQLITE_ROW) {
                version = columnText(stmt, 0);
            }
            finalize(stmt);
        }
    }
    if (db) {
        close(db);
    }
    // "4.19.0 community"; an empty answer means plain SQLite, no codec.
    int found = version.empty() ? 0 : std::atoi(version.c_str());
    if (found >= major) {
        return {};
    }
    const std::string foundText = version.empty() ? std::string("no cipher support") : version;
    return "the SQLCipher library found (" + foundText + ") is too old to read rekordbox's OneLibrary; SQLCipher "
           + std::to_string(major) + " or later is needed";
}

SqlCipherLibrary::~SqlCipherLibrary()
{
    // The last one out unloads the library, which shuts SQLCipher down:
    // not while another thread is starting it (libraryStartLock()).
    const std::lock_guard<std::mutex> oneAtATime(libraryStartLock());
    delete m_fns;
    if (m_module) {
        unloadLibrary(m_module);
    }
}

int SqlCipherLibrary::open(const char *filename, sqlite3 **db, int flags) const
{
    return m_fns->open(filename, db, flags, nullptr);
}
int SqlCipherLibrary::close(sqlite3 *db) const
{
    return m_fns->close(db);
}
int SqlCipherLibrary::exec(sqlite3 *db, const char *sql) const
{
    return m_fns->exec(db, sql, nullptr, nullptr, nullptr);
}
int SqlCipherLibrary::prepare(sqlite3 *db, const char *sql, sqlite3_stmt **stmt) const
{
    return m_fns->prepare(db, sql, -1, stmt, nullptr);
}
int SqlCipherLibrary::step(sqlite3_stmt *stmt) const
{
    return m_fns->step(stmt);
}
int SqlCipherLibrary::finalize(sqlite3_stmt *stmt) const
{
    return m_fns->finalize(stmt);
}
int SqlCipherLibrary::bindInt64(sqlite3_stmt *stmt, int index, int64_t value) const
{
    return m_fns->bindInt64(stmt, index, value);
}
int SqlCipherLibrary::bindText(sqlite3_stmt *stmt, int index, const std::string &value) const
{
    return m_fns->bindText(stmt, index, value.c_str(), static_cast<int>(value.size()),
                            reinterpret_cast<void (*)(void *)>(SqliteTransient));
}
int SqlCipherLibrary::bindNull(sqlite3_stmt *stmt, int index) const
{
    return m_fns->bindNull(stmt, index);
}
int64_t SqlCipherLibrary::columnInt64(sqlite3_stmt *stmt, int index) const
{
    return m_fns->columnInt64(stmt, index);
}
std::string SqlCipherLibrary::columnText(sqlite3_stmt *stmt, int index) const
{
    const unsigned char *text = m_fns->columnText(stmt, index);
    return text ? reinterpret_cast<const char *>(text) : "";
}
int SqlCipherLibrary::columnType(sqlite3_stmt *stmt, int index) const
{
    return m_fns->columnType(stmt, index);
}
std::string SqlCipherLibrary::errmsg(sqlite3 *db) const
{
    const char *msg = m_fns->errmsg(db);
    return msg ? msg : "unknown error";
}
int SqlCipherLibrary::extendedErrcode(sqlite3 *db) const
{
    return m_fns->extendedErrcode(db);
}
int SqlCipherLibrary::busyTimeout(sqlite3 *db, int milliseconds) const
{
    return m_fns->busyTimeout(db, milliseconds);
}
int SqlCipherLibrary::noCheckpointOnClose(sqlite3 *db) const
{
    // SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE (SQLite 3.16, older than any
    // SQLCipher 4), spelled out as the rest of this file does.
    constexpr int NoCheckpointOnClose = 1006;
    if (!m_fns->dbConfig) {
        return 1;  // SQLITE_ERROR
    }
    return m_fns->dbConfig(db, NoCheckpointOnClose, 1, static_cast<int *>(nullptr));
}

SqlCipherDb::SqlCipherDb(const SqlCipherLibrary &lib, const std::string &path, bool readOnly) : m_lib(lib)
{
    // Counted here rather than at each call site: the expensive part is
    // the key derivation every open pays, and this is the one place every
    // open goes through.
    WorkCounters::instance().noteEncryptedDatabaseOpen();
    // Not for writing while a backup or a restore has the stick (#402):
    // the open alone may roll a journal back.
    if (!readOnly) {
        if (const auto job = StickJobGate::instance().jobAt(pathFromUtf8(path))) {
            throw SqlCipherError("onelibrary: " + StickJobGate::refusalSentence(job->purpose), SQLITE_CANTOPEN);
        }
    }
    int flags = readOnly ? 0x00000001 /* SQLITE_OPEN_READONLY */ : (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    const int rc = lib.open(path.c_str(), &m_db, flags);
    if (rc != SQLITE_OK) {
        const int code = resultCode(lib, m_db, rc);
        std::string message = m_db ? lib.errmsg(m_db) : "failed to open database";
        if (m_db) {
            lib.close(m_db);
        }
        throw SqlCipherError("onelibrary: failed to open " + path + ": " + message, code);
    }
    // A connection waits for a lock, it does not fail on it. Reads share
    // one read copy (database_read_copy.hpp), a WAL-mode database: the
    // first connection to a fresh copy recovers its write-ahead log under
    // a lock, and a connection that closes takes the file for itself for a
    // moment. A second read opening in either moment was refused at once
    // with "database is locked", so two reads after a save could fail one
    // of them. A write meets the same moments on the stick's own file, and
    // a save that did was rolled back. The call touches no page, so it is
    // safe before the key is given. OneLibraryCueWriter sets a shorter
    // wait where it folds the log.
    (void)lib.busyTimeout(m_db, BusyTimeoutMs);
}

void settleEncryptedSidecars(const std::string &path, bool waits, const std::function<bool()> &mayRead, bool &busy,
                             bool &mayHaveWritten)
{
    SqlCipherLibrary lib;
    SqlCipherDb db(lib, path, false);
    if (mayRead && !mayRead()) {
        busy = true;
        throw std::runtime_error("onelibrary: another program has it open or changed it");
    }
    bool read = false;
    try {
        if (!waits) {
            (void)lib.busyTimeout(db.handle(), 0);
        }
        db.exec(oneLibraryKeyPragma(path));
        // Alone or not at all, as settleSidecarsInPlace() has it.
        db.exec("PRAGMA locking_mode=EXCLUSIVE;");
        db.exec("SELECT count(*) FROM sqlite_master;");
        read = true;
        (void)lib.busyTimeout(db.handle(), SqlCipherDb::BusyTimeoutMs);
        db.exec("PRAGMA wal_checkpoint(TRUNCATE);");
    } catch (const SqlCipherError &e) {
        const int primary = e.code() & 0xff;
        busy = primary == SQLITE_BUSY || primary == SQLITE_LOCKED;
        mayHaveWritten = read || !busy;
        throw;
    }
}

SqlCipherDb::~SqlCipherDb()
{
    if (m_db) {
        m_lib.close(m_db);
    }
}

void SqlCipherDb::exec(const std::string &sql) const
{
    const int rc = m_lib.exec(m_db, sql.c_str());
    if (rc != SQLITE_OK) {
        throw SqlCipherError("onelibrary: statement failed: " + m_lib.errmsg(m_db), resultCode(m_lib, m_db, rc));
    }
}

SqlCipherStatement::SqlCipherStatement(const SqlCipherDb &db, const std::string &sql) : m_db(db)
{
    const int rc = db.lib().prepare(db.handle(), sql.c_str(), &m_stmt);
    if (rc != SQLITE_OK) {
        throw SqlCipherError("onelibrary: failed to prepare statement: " + db.lib().errmsg(db.handle()),
                             resultCode(db.lib(), db.handle(), rc));
    }
}

SqlCipherStatement::~SqlCipherStatement()
{
    m_db.lib().finalize(m_stmt);
}

void SqlCipherStatement::bindInt64(int index, int64_t value)
{
    m_db.lib().bindInt64(m_stmt, index, value);
}
void SqlCipherStatement::bindText(int index, const std::string &value)
{
    m_db.lib().bindText(m_stmt, index, value);
}
void SqlCipherStatement::bindNull(int index)
{
    m_db.lib().bindNull(m_stmt, index);
}

void SqlCipherStatement::run()
{
    const int rc = m_db.lib().step(m_stmt);
    if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
        throw SqlCipherError("onelibrary: statement failed: " + m_db.lib().errmsg(m_db.handle()),
                             resultCode(m_db.lib(), m_db.handle(), rc));
    }
}

bool SqlCipherStatement::step()
{
    const int rc = m_db.lib().step(m_stmt);
    if (rc == SQLITE_ROW) {
        return true;
    }
    if (rc == SQLITE_DONE) {
        return false;
    }
    throw SqlCipherError("onelibrary: statement failed: " + m_db.lib().errmsg(m_db.handle()),
                         resultCode(m_db.lib(), m_db.handle(), rc));
}

int64_t SqlCipherStatement::columnInt64(int index)
{
    return m_db.lib().columnInt64(m_stmt, index);
}
std::string SqlCipherStatement::columnText(int index)
{
    return m_db.lib().columnText(m_stmt, index);
}
bool SqlCipherStatement::columnIsNull(int index)
{
    return m_db.lib().columnType(m_stmt, index) == SQLITE_NULL;
}

}  // namespace seabass::infrastructure::onelibrary
