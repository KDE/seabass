// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// DatabaseReadCopy: a WAL-mode database read from a copy, read-only,
// without touching the original (#105).
//
// Case 1 is the one macOS's own SQLite fails without the empty -wal the
// copy makes (track_field_edit_change_test case 18 found it): a WAL-mode
// database whose -wal is gone, as SQLite leaves one after the last
// connection closes, cannot be opened read-only by that library unless a
// -wal exists beside it.

#include <sqlite3.h>

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif

#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/file_holders.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/sqlite_pending_journal.hpp"
#include "infrastructure/stick_catalog_stamps.hpp"
#include "infrastructure/undo_fingerprint.hpp"
#include "infrastructure/unreadable_for_testing.hpp"
#include "one_time_step.hpp"
#include "scratch_path.hpp"
#include "unlookable.hpp"

namespace fs = std::filesystem;
using namespace seabass::infrastructure;
using seabass::pathToUtf8;
using seabass::infrastructure::DatabaseReadCopy;
using seabass::infrastructure::isWalModeSqlite;

namespace
{

void exec(sqlite3 *db, const char *sql)
{
    char *message = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &message) != SQLITE_OK) {
        std::cerr << sql << ": " << (message ? message : "") << "\n";
        sqlite3_free(message);
        assert(false && "the statement ran");
    }
}

sqlite3 *open(const fs::path &db, int flags)
{
    sqlite3 *handle = nullptr;
    const int rc = sqlite3_open_v2(pathToUtf8(db).c_str(), &handle, flags, nullptr);
    if (rc != SQLITE_OK) {
        std::cerr << "open " << pathToUtf8(db) << ": " << (handle ? sqlite3_errmsg(handle) : "out of memory") << "\n";
        sqlite3_close(handle);
        assert(false && "the database opens");
    }
    return handle;
}

// The rows a read-only connection sees, or -1 with the error printed:
// the first statement is where macOS's SQLite refuses a WAL-mode
// database without its -wal, after a successful open.
int trackCountReadOnly(const fs::path &db)
{
    sqlite3 *handle = open(db, SQLITE_OPEN_READONLY);
    sqlite3_stmt *stmt = nullptr;
    int count = -1;
    if (sqlite3_prepare_v2(handle, "SELECT count(*) FROM Track", -1, &stmt, nullptr) != SQLITE_OK) {
        std::cerr << "prepare on " << pathToUtf8(db) << ": " << sqlite3_errmsg(handle) << "\n";
    } else if (sqlite3_step(stmt) == SQLITE_ROW) {
        count = sqlite3_column_int(stmt, 0);
    } else {
        std::cerr << "step on " << pathToUtf8(db) << ": " << sqlite3_errmsg(handle) << "\n";
    }
    sqlite3_finalize(stmt);
    sqlite3_close(handle);
    return count;
}

// Every file in the folder with its size and modification time.
std::map<std::string, std::pair<std::uintmax_t, fs::file_time_type>> listing(const fs::path &folder)
{
    std::map<std::string, std::pair<std::uintmax_t, fs::file_time_type>> files;
    for (const auto &entry : fs::recursive_directory_iterator(folder)) {
        if (entry.is_regular_file()) {
            files[pathToUtf8(entry.path())] = {entry.file_size(), entry.last_write_time()};
        }
    }
    return files;
}

// How many read-copy folders this process owns in the temporary folder.
int ownCopyFolders()
{
    const std::string prefix = std::string(seabass::infrastructure::ReadCopyPrefix)
        + seabass::infrastructure::readCopyOwnerTag();
    int count = 0;
    for (const auto &entry : fs::directory_iterator(fs::temp_directory_path())) {
        if (pathToUtf8(entry.path().filename()).rfind(prefix, 0) == 0) {
            ++count;
        }
    }
    return count;
}

}  // namespace

int main()
{
    const fs::path root = seabass::testing::scratchRoot() / "database_read_copy";
    fs::remove_all(root);
    const fs::path database2 = root / "Engine Library" / "Database2";
    fs::create_directories(database2);
    const fs::path db = database2 / "m.db";
    const fs::path wal = database2 / "m.db-wal";
    const fs::path shm = database2 / "m.db-shm";
    {
        sqlite3 *handle = open(db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
        exec(handle, "CREATE TABLE Track (id INTEGER PRIMARY KEY, path TEXT)");
        exec(handle, "INSERT INTO Track (path) VALUES ('a.mp3'), ('b.mp3'), ('c.mp3')");
        exec(handle, "PRAGMA journal_mode=WAL");
        sqlite3_close(handle);
    }
    // The switch to WAL mode opens no WAL itself, so a connection closed
    // straight after it leaves no -wal or -shm with any SQLite (measured:
    // macOS's 3.51, upstream 3.53). A connection that then reads or
    // writes opens both, and there the libraries part: upstream deletes
    // them when the last connection closes, macOS's keeps them (case 2
    // cleans up after its own). The case here is the database without
    // them, which is how a stick arrives from a writer that closed.
    assert(isWalModeSqlite(db) && "the database is in WAL mode");
    assert(!fs::exists(wal) && !fs::exists(shm) && "and has no -wal or -shm beside it");

    // Case 1: a WAL-mode database with no -wal is read whole from its
    // copy, read-only, and the original is not touched.
    {
        const auto before = listing(root);
        fs::path copyRoot;
        {
            const DatabaseReadCopy copy(db, fs::path("Database2") / "m.db");
            copyRoot = copy.root();
            assert(copy.path() == copyRoot / "Database2" / "m.db");
            assert(fs::is_regular_file(copy.path()) && "the database is copied");
            fs::path copyWal = copy.path();
            copyWal += "-wal";
            assert(fs::is_regular_file(copyWal) && fs::file_size(copyWal) == 0 && "with an empty -wal beside it");
            assert(trackCountReadOnly(copy.path()) == 3 && "the copy is read read-only, whole");
        }
        assert(!fs::exists(copyRoot) && "the copy goes with the object");
        assert(listing(root) == before && "nothing on the stick changed");
        assert(!fs::exists(wal) && !fs::exists(shm) && "the stick got no -wal or -shm");
        std::cout << "case 1 (a WAL-mode database without its -wal is read from a copy) OK\n";
    }

    // Case 2: a row only the -wal holds (a writer with checkpoints off
    // still has the database open) is in the copy too.
    {
        sqlite3 *held = open(db, SQLITE_OPEN_READWRITE);
        exec(held, "PRAGMA wal_autocheckpoint = 0");
        exec(held, "INSERT INTO Track (path) VALUES ('only-in-the-wal.mp3')");
        assert(fs::is_regular_file(wal) && fs::file_size(wal) > 0 && "the new row is in the -wal");
        {
            const DatabaseReadCopy copy(db, fs::path("Database2") / "m.db");
            fs::path copyWal = copy.path();
            copyWal += "-wal";
            assert(fs::file_size(copyWal) == fs::file_size(wal) && "the -wal is copied as it is");
            assert(trackCountReadOnly(copy.path()) == 4 && "the copy holds the row the -wal holds");
        }
        sqlite3_close(held);
        std::cout << "case 2 (a row only the -wal holds is in the copy) OK\n";
    }

    // Case 3: a -wal that cannot be looked at is not "no -wal". The copy
    // refuses rather than standing an empty one in for it, and leaves no
    // folder behind. A symlink loop is what makes the look fail without
    // touching permissions; making one needs a privilege on Windows, so
    // the case is POSIX only.
#if !defined(_WIN32)
    {
        fs::remove(wal);
        fs::remove(shm);
        fs::create_symlink("m.db-wal", wal);
        std::error_code ec;
        assert(!fs::is_regular_file(wal, ec) && ec && "the loop is a look that fails, not a missing file");
        const auto copiesBefore = ownCopyFolders();
        bool refused = false;
        try {
            const DatabaseReadCopy copy(db, fs::path("Database2") / "m.db");
        } catch (const std::runtime_error &e) {
            refused = std::string(e.what()).find("m.db-wal") != std::string::npos;
        }
        assert(refused && "the copy refuses, naming the -wal");
        assert(ownCopyFolders() == copiesBefore && "and leaves no folder behind");
        fs::remove(wal);
        std::cout << "case 3 (a -wal that cannot be looked at refuses the copy) OK\n";
    }
#endif

    // A database the stick holds read-only, left mid-write: its copy can
    // be written, so its journal is rolled back in it. Made read-only by
    // the call that creates it. POSIX only, as that call is.
#if !defined(_WIN32)
    {
        const fs::path from = root / "readonly-from.db";
        const fs::path mid = root / "readonly.db";
        sqlite3 *writer = nullptr;
        assert(sqlite3_open(from.c_str(), &writer) == SQLITE_OK);
        // cache_spill, not cache_size, is what makes the update spill its
        // changed pages into the file before COMMIT, which syncs the journal
        // and gives it its live header: only then is it hot. Apple's SQLite
        // spills nothing below its own cache_spill default of 20000 pages,
        // and left this journal with a zeroed header, one no read rolls back.
        // Twenty rows, as the pages of the one row being written are pinned
        // and never spill; the rows already written do.
        exec(writer, "CREATE TABLE t(v);");
        for (int row = 0; row < 20; ++row) {
            exec(writer, "INSERT INTO t VALUES(zeroblob(90000));");
        }
        exec(writer, "PRAGMA cache_size=2; PRAGMA cache_spill=2; BEGIN;");
        exec(writer, "UPDATE t SET v = randomblob(90000);");
        assert(seabass::infrastructure::hasPendingJournal(from) && "the journal to copy is hot");
        for (const char *suffix : {"", "-journal"}) {
            fs::path source = from;
            source += suffix;
            fs::path target = mid;
            target += suffix;
            std::ifstream in(source, std::ios::binary);
            const std::string bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
            assert(!bytes.empty());
            const int fd = ::open(target.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0444);
            assert(fd >= 0 && ::write(fd, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size()));
            ::close(fd);
        }
        sqlite3_close(writer);
        const auto read = seabass::infrastructure::StickDatabaseRead::file(mid);
        assert(read.copied());
        assert((fs::status(read.path()).permissions() & fs::perms::owner_write) != fs::perms::none);
        // Rolled back: the journal is gone, or SQLite has finished with it
        // (truncated, or its header zeroed) and it is no longer hot.
        assert(!seabass::infrastructure::hasPendingJournal(read.path()) && "rolled back in the copy");
        // And what it reads is what was committed, none of the pages the
        // update left in the stick's file.
        sqlite3 *copy = nullptr;
        sqlite3_stmt *asBefore = nullptr;
        assert(sqlite3_open_v2(read.path().c_str(), &copy, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
        assert(sqlite3_prepare_v2(copy, "SELECT count(*) FROM t WHERE v = zeroblob(90000)", -1, &asBefore, nullptr)
               == SQLITE_OK);
        assert(sqlite3_step(asBefore) == SQLITE_ROW && sqlite3_column_int(asBefore, 0) == 20 && "nothing half written");
        sqlite3_finalize(asBefore);
        sqlite3_close(copy);
        assert((fs::status(mid).permissions() & fs::perms::owner_write) == fs::perms::none && "the stick's own as it was");
        std::cout << "a read-only database left mid-write is read from a copy OK\n";
    }
#endif

    // 4. The sweep of copies a crashed Seabass left never throws, and one
    //    that cannot be removed does not keep the rest: the remover here
    //    takes empty folders only, and one has a file in it (#228). In a
    //    temporary folder of its own, as the sweep takes all it finds.
    {
        using namespace seabass::infrastructure;
        const fs::path temp = root / "temp";
        const std::string dead = std::string(ReadCopyPrefix) + "999999999-1-1-";
        for (int i = 0; i < 20; ++i) {
            fs::create_directories(temp / (dead + std::to_string(i)));
        }
        std::ofstream(temp / (dead + "0") / "m.db") << "stuck";
        fs::create_directories(temp / (ReadCopyPrefix + readCopyOwnerTag() + "1-1"));
        fs::create_directories(temp / "someone-elses");
        for (const char *variable : {"TMPDIR", "TMP", "TEMP"}) {
            seabass::testing::detail::setPathEnv(variable, temp);
        }
        assert(fs::equivalent(fs::temp_directory_path(), temp));
        const auto left = [&temp] { return std::distance(fs::directory_iterator(temp), fs::directory_iterator()); };
        int asked = 0;
        removeStaleReadCopies([&asked](const fs::path &, std::error_code &) {
            ++asked;
            throw std::runtime_error("stuck");
        });
        assert(asked == 20 && left() == 22);
        removeStaleReadCopies([](const fs::path &path, std::error_code &ec) { fs::remove(path, ec); });
        assert(left() == 3 && "the stuck one, the live one and someone else's");
        removeStaleReadCopies();
        assert(left() == 2);
        std::cout << "case 4 (the sweep of stale copies survives a stuck one) OK\n";
    }

    // Case 5: a file that could not be read (#271). Its stamp equals none,
    // the read cache neither serves nor keeps a copy on the strength of
    // it, and only a caller that asks goes by its size and time.
    {
        const fs::path anlz = root / "ANLZ0000.DAT";
        std::ofstream(anlz) << "before";
        const std::vector<std::string> files{pathToUtf8(anlz)};
        const fs::path relative = fs::path("Database2") / "m.db";
        StickReadSnapshots &cache = StickReadSnapshots::instance();
        const auto kept = cache.snapshotOf(db, relative);
        assert(kept && cache.snapshotOf(db, relative, false) == kept);
        const StickDatabaseStamp dbRead = StickDatabaseStamp::of(db);
        const StickCatalogStamps anlzRead = stampStickCatalogs({}, {}, files);

        fileIsUnreadableForTesting() = [](const std::string &) { return true; };
        const StickDatabaseStamp dbHeld = StickDatabaseStamp::of(db);
        const StickCatalogStamps anlzHeld = stampStickCatalogs({}, {}, files);
        assert(!dbHeld.db.headRead && !(dbHeld == dbHeld) && !(dbHeld == dbRead) && !(dbRead == dbHeld));
        assert(dbHeld.sameAsFarAsRead(dbRead) && dbRead.sameAsFarAsRead(dbHeld));
        assert(cache.snapshotOf(db, relative, false) == nullptr && "a kept copy is not served");
        cache.forget();
        bool threw = false;
        try {
            cache.snapshotOf(db, relative);
        } catch (const std::exception &) {
            threw = true;
        }
        assert(threw && "none is made");
        fileIsUnreadableForTesting() = nullptr;
        assert(cache.snapshotOf(db, relative, false) == nullptr && "and none was kept");

        assert(dbRead == StickDatabaseStamp::of(db));
        assert(stickCatalogsChangedSince(anlzRead, {}, {}, files).empty());
        assert(stickCatalogsChangedSince(anlzHeld, {}, {}, files).size() == 1);
        assert(stickCatalogsChangedSince(anlzHeld, {}, {}, files, Unread::BySizeAndTime).empty());
        const auto time = fs::last_write_time(anlz);
        std::ofstream(anlz) << "theirs";
        fs::last_write_time(anlz, time + std::chrono::seconds(2));
        assert(stickCatalogsChangedSince(anlzHeld, {}, {}, files, Unread::BySizeAndTime).size() == 1);
        fs::last_write_time(anlz, time);
        assert(stickCatalogsChangedSince(anlzRead, {}, {}, files, Unread::BySizeAndTime).size() == 1
               && "what was read is still compared");
        fs::remove(anlz);
        std::cout << "case 5 (a file that could not be read is compared by size and time only when asked) OK\n";
    }

    // Case 5b: a commit in the step of the stick's time in which the database
    // was looked at leaves its size, time and first bytes (#493). Seen all
    // the same, in the database and in its log; and no change is none.
    {
        const fs::path engine = root / "one step";
        fs::create_directories(engine / "Database2");
        const fs::path m = engine / "Database2" / "m.db";
        const std::string was(5000, 'a');
        const auto put = [](const fs::path &file, const std::string &bytes) { std::ofstream(file, std::ios::binary) << bytes; };
        for (const std::string suffix : {"", "-wal"}) {
            put(m, was);
            put(pathToUtf8(m) + "-wal", was);
            const seabass::testing::OneTimeStep step(std::chrono::seconds(1));
            const StickCatalogStamps before = stampStickCatalogs({}, pathToUtf8(engine));
            for (const Unread unread : {Unread::Changed, Unread::BySizeAndTime}) {
                assert(stickCatalogsChangedSince(before, {}, pathToUtf8(engine), {}, unread).empty() && "nothing written");
            }
            put(pathToUtf8(m) + suffix, was.substr(0, 4999) + "b");
            for (const Unread unread : {Unread::Changed, Unread::BySizeAndTime}) {
                assert(stickCatalogsChangedSince(before, {}, pathToUtf8(engine), {}, unread) == std::vector<std::string>{"m.db"});
            }
        }
        fs::remove_all(engine);
        std::cout << "case 5b (a database written again in the same step of the stick's time) OK\n";
    }

    // Case 5d (#520): on FAT and exFAT under Windows a program that has the
    // database open writes it without moving its time until it lets go. Held
    // by another program at the first stamp, or where Windows can't say who
    // has it, it is stamped by all of its content; written with its size,
    // time and first bytes as they were, and let go of before the second
    // stamp, the write is still seen.
    {
        using seabass::infrastructure::FileHolders;
        const fs::path engine = root / "held at the stamp";
        fs::create_directories(engine / "Database2");
        const fs::path m = engine / "Database2" / "m.db";
        const std::string was(5000, 'a');
        const auto put = [](const fs::path &file, const std::string &bytes) { std::ofstream(file, std::ios::binary) << bytes; };
        const auto old = fs::file_time_type::clock::now() - std::chrono::hours(1);
        seabass::infrastructure::fileTimeHooksForTesting() = {[old](const fs::path &, fs::file_time_type) { return old; }, {}};
        bool allSeen = true;
        for (const auto atTheStamp : {FileHolders::Answer::Others, FileHolders::Answer::CannotTell}) {
            for (const bool toldLater : {true, false}) {
                put(m, was);
                std::optional<FileHolders> answer = FileHolders{atTheStamp, {}};
                if (atTheStamp == FileHolders::Answer::Others) {
                    answer->others = {{4242, "Engine DJ"}};
                }
                seabass::infrastructure::whoHasOpenForTesting() = [&answer, m](const std::string &path) -> std::optional<FileHolders> {
                    return seabass::pathFromUtf8(path) == m ? answer : std::nullopt;
                };
                const StickCatalogStamps before = stampStickCatalogs({}, pathToUtf8(engine));
                if (!before.at(pathToUtf8(m)).db.head.starts_with("whole:")) {
                    std::cerr << "FAILED: case 5d, held at the stamp: not stamped by all of its content\n";
                    allSeen = false;
                }
                put(m, was.substr(0, 4999) + "b");
                // Let go of: nobody has it, or still nobody can tell.
                answer = toldLater ? std::nullopt : std::optional<FileHolders>(FileHolders{FileHolders::Answer::CannotTell, {}});
                for (const Unread unread : {Unread::Changed, Unread::BySizeAndTime}) {
                    const bool seen = stickCatalogsChangedSince(before, {}, pathToUtf8(engine), {}, unread) == std::vector<std::string>{"m.db"};
                    if (!seen) {
                        std::cerr << "FAILED: case 5d, held at the stamp ("
                                  << (atTheStamp == FileHolders::Answer::Others ? "Engine DJ" : "nobody can tell")
                                  << "), written with its time frozen, " << (toldLater ? "let go of" : "still nobody can tell")
                                  << ": the write is not seen\n";
                    }
                    allSeen = allSeen && seen;
                }
            }
        }
        seabass::infrastructure::whoHasOpenForTesting() = nullptr;
        seabass::infrastructure::fileTimeHooksForTesting() = {};
        assert(allSeen && "a write while held, with its time frozen, is seen");
        fs::remove_all(engine);
        std::cout << "case 5d (a database written with its time frozen while another program had it) OK\n";
    }

    // Case 5c: the read copy after a commit in the same step of the stick's
    // time (#505). In WAL mode it leaves the size, the time and the first
    // bytes, and no log once that is folded in.
    for (const auto ahead : {std::chrono::seconds(1), std::chrono::seconds(-1), std::chrono::seconds(3600)}) {
        const fs::path library = root / "one step read";
        const fs::path relative = fs::path("Database2") / "m.db";
        const fs::path m = library / relative;
        fs::create_directories(m.parent_path());
        const auto write = [&m](const char *sql) {
            sqlite3 *handle = open(m, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
            exec(handle, sql);
            exec(handle, "PRAGMA wal_checkpoint(TRUNCATE)");
            sqlite3_close(handle);
            for (const char *suffix : {"-wal", "-shm"}) {
                fs::remove(pathToUtf8(m) + suffix);  // macOS's SQLite leaves them
            }
        };
        const auto rowIn = [](const std::shared_ptr<const DatabaseReadCopy> &copy) {
            sqlite3 *handle = open(copy->path(), SQLITE_OPEN_READONLY);
            sqlite3_stmt *stmt = nullptr;
            assert(sqlite3_prepare_v2(handle, "SELECT path FROM Track", -1, &stmt, nullptr) == SQLITE_OK
                   && sqlite3_step(stmt) == SQLITE_ROW);
            const std::string row = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
            sqlite3_finalize(stmt);
            sqlite3_close(handle);
            return row;
        };
        write("PRAGMA journal_mode=WAL; CREATE TABLE Track (id INTEGER PRIMARY KEY, path TEXT); "
              "INSERT INTO Track (path) VALUES ('one.mp3')");
        StickReadSnapshots &cache = StickReadSnapshots::instance();
        auto clock = std::chrono::steady_clock::now();
        StickReadSnapshots::clockForTesting() = [&clock] { return clock; };
        const seabass::testing::OneTimeStep step(ahead);

        const auto first = cache.snapshotOf(m, relative);
        const StickDatabaseStamp was = StickDatabaseStamp::of(m);
        write("UPDATE Track SET path = 'two.mp3'");
        assert(was == StickDatabaseStamp::of(m) && "the case: nothing but the content tells");
        clock += std::chrono::seconds(1);
        const auto second = cache.snapshotOf(m, relative);
        assert(rowIn(second) == "two.mp3" && "a read after the commit has it");
        assert(rowIn(first) == "one.mp3" && "a read that has the old copy keeps it");

        // Nothing written: the same copy, compared again, and nothing made
        // beside the database.
        const auto beside = listing(library);
        clock += std::chrono::seconds(1);
        auto read = undoFingerprintBytesRead();
        assert(cache.snapshotOf(m, relative) == second && undoFingerprintBytesRead() == read + fs::file_size(m));
        assert(listing(library) == beside);
        // The GUI thread reads no database, also when a comparison is due.
        clock += std::chrono::seconds(1);
        read = undoFingerprintBytesRead();
        assert(cache.snapshotOf(m, relative, false) == second && undoFingerprintBytesRead() == read);
        // Past the step it is compared once more, and never again, whatever
        // the file's time says.
        clock += StickReadSnapshots::HidesAWriteFor;
        assert(cache.snapshotOf(m, relative) == second && undoFingerprintBytesRead() == read + fs::file_size(m));
        clock += std::chrono::seconds(1);
        assert(cache.snapshotOf(m, relative) == second && undoFingerprintBytesRead() == read + fs::file_size(m));

        // Written while it is copied: copied again.
        cache.forget();
        int tries = 0;
        StickReadSnapshots::copyHookForTesting() = [&] {
            if (++tries == 1) {
                write("UPDATE Track SET path = 'six.mp3'");
            }
        };
        assert(rowIn(cache.snapshotOf(m, relative)) == "six.mp3" && tries == 2);
        StickReadSnapshots::copyHookForTesting() = nullptr;

        // Only its log written: a row that is in the -wal alone.
        {
            sqlite3 *held = open(m, SQLITE_OPEN_READWRITE);
            exec(held, "PRAGMA wal_autocheckpoint = 0; UPDATE Track SET path = 'ten.mp3'");
            assert(rowIn(cache.snapshotOf(m, relative)) == "ten.mp3");
            sqlite3_close(held);
        }

        // Written while a slow stick is copied, which outlasts the step: the
        // time hid the write, although it no longer hides one.
        cache.forget();
        tries = 0;
        StickReadSnapshots::copyHookForTesting() = [&] {
            if (++tries == 1) {
                write("UPDATE Track SET path = 'old.mp3'");
                step.clockMovesOn(std::chrono::seconds(5));
            }
        };
        assert(rowIn(cache.snapshotOf(m, relative)) == "old.mp3" && tries == 2 && "a copy that took longer than the step");
        StickReadSnapshots::copyHookForTesting() = nullptr;
        cache.forget();
        StickReadSnapshots::clockForTesting() = nullptr;
        fs::remove_all(library);
    }
    std::cout << "case 5c (a read after a commit in the same step of the stick's time) OK\n";

    // Case 5e (#522): a read copy while another program has the library
    // open. On FAT and exFAT under Windows its writes leave the time as it
    // was until it lets go. In WAL mode a commit after the -wal started over
    // leaves the -wal's size and first bytes as they were too, and the
    // database's: only the -wal's content tells. Held, the -wal is compared
    // by all of its content; held by nobody, nothing is read whole; held
    // past 32 MiB, it is not read whole either, so no read waits on a hash.
    // Never an open shared with nobody: these stamps are taken in loops.
    {
        using seabass::infrastructure::FileHolders;
        const fs::path library = root / "held read";
        const fs::path relative = fs::path("Database2") / "m.db";
        const fs::path m = library / relative;
        const fs::path wal = pathToUtf8(m) + "-wal";
        fs::create_directories(m.parent_path());
        const auto rowIn = [](const std::shared_ptr<const DatabaseReadCopy> &copy) {
            sqlite3 *handle = open(copy->path(), SQLITE_OPEN_READONLY);
            sqlite3_stmt *stmt = nullptr;
            assert(sqlite3_prepare_v2(handle, "SELECT path FROM Track WHERE id = 1", -1, &stmt, nullptr) == SQLITE_OK
                   && sqlite3_step(stmt) == SQLITE_ROW);
            const std::string row = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
            sqlite3_finalize(stmt);
            sqlite3_close(handle);
            return row;
        };
        const auto old = fs::file_time_type::clock::now() - std::chrono::hours(1);
        bool allSeen = true;
        const auto fail = [&allSeen](const std::string &what) {
            std::cerr << "FAILED: case 5e, " << what << "\n";
            allSeen = false;
        };
        for (const auto holder : {FileHolders::Answer::Others, FileHolders::Answer::CannotTell, FileHolders::Answer::Nobody}) {
            const std::string who = holder == FileHolders::Answer::Others ? "Engine DJ has it"
                                  : holder == FileHolders::Answer::CannotTell ? "nobody can tell who has it"
                                                                              : "nobody has it";
            fs::remove_all(library);
            fs::create_directories(m.parent_path());
            // The other program: a connection kept open, its -wal checkpointed
            // so that the next commit starts it over from the front.
            sqlite3 *held = open(m, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
            exec(held, "PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0; "
                       "CREATE TABLE Track (id INTEGER PRIMARY KEY, path TEXT, pad BLOB)");
            exec(held, "BEGIN; WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 200) "
                       "INSERT INTO Track (path, pad) SELECT 'zero.mp3', randomblob(3000) FROM n; COMMIT");
            exec(held, "PRAGMA wal_checkpoint(PASSIVE)");
            exec(held, "UPDATE Track SET path = 'one.mp3' WHERE id = 1");
            seabass::infrastructure::fileTimeHooksForTesting() = {[old](const fs::path &, fs::file_time_type) { return old; }, {}};
            seabass::infrastructure::whoHasOpenForTesting() = [holder](const std::string &) -> std::optional<FileHolders> {
                FileHolders answer{holder, {}};
                if (holder == FileHolders::Answer::Others) {
                    answer.others = {{4242, "Engine DJ"}};
                }
                return answer;
            };
            const std::uint64_t opens = opensWithoutSharing();
            StickReadSnapshots &cache = StickReadSnapshots::instance();
            cache.forget();
            const auto first = cache.snapshotOf(m, relative);
            if (rowIn(first) != "one.mp3") {
                fail(who + ": the first copy does not have the first commit");
            }
            const StickDatabaseStamp was = StickDatabaseStamp::of(m);
            const auto walSize = fs::file_size(wal);
            exec(held, "UPDATE Track SET path = 'two.mp3' WHERE id = 1");
            // The case: size, time and first bytes all as they were.
            assert(was == StickDatabaseStamp::of(m) && fs::file_size(wal) == walSize);
            const std::uint64_t read = undoFingerprintBytesRead();
            const auto second = cache.snapshotOf(m, relative);
            const std::uint64_t readWhole = undoFingerprintBytesRead() - read;
            if (holder != FileHolders::Answer::Nobody) {
                if (rowIn(second) != "two.mp3") {
                    fail(who + ", a second commit with the -wal's size and time kept: the read copy is the old one");
                }
            } else if (second != first || readWhole != 0) {
                // Held by nobody the time counts, as it always did: nothing
                // read whole, and the copy by the stamp alone.
                fail(who + ": " + std::to_string(readWhole) + " bytes read whole, or another copy taken");
            }
            // Nothing written since: the same copy, also for a row's read
            // that does not wait for a copy.
            const auto third = cache.snapshotOf(m, relative);
            if (third != second || cache.snapshotOf(m, relative, false) != second) {
                fail(who + ": nothing written since, and yet another copy");
            }
            if (opensWithoutSharing() != opens) {
                fail(who + ": opened shared with nobody " + std::to_string(opensWithoutSharing() - opens) + " times");
            }
            if (holder == FileHolders::Answer::Others) {
                // A -wal past 32 MiB is not read whole: its first bytes, as
                // before, rather than a page waiting on its hash.
                exec(held, "BEGIN; WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 9000) "
                           "INSERT INTO Track (path, pad) SELECT 'big.mp3', randomblob(4000) FROM n; COMMIT");
                assert(fs::file_size(wal) > (32u << 20));
                cache.snapshotOf(m, relative);
                const std::uint64_t before = undoFingerprintBytesRead();
                cache.snapshotOf(m, relative);
                if (undoFingerprintBytesRead() != before) {
                    fail(who + ": a -wal past 32 MiB was read whole");
                }
            }
            cache.forget();
            seabass::infrastructure::whoHasOpenForTesting() = nullptr;
            seabass::infrastructure::fileTimeHooksForTesting() = {};
            sqlite3_close(held);
        }
        assert(allSeen && "a read copy taken while another program has the library open is never older than it");
        fs::remove_all(library);
        std::cout << "case 5e (a read copy while another program has the library open) OK\n";
    }

    // Case 5f (#522): a journal its first bytes hold whole, such as the empty
    // one SQLite leaves in TRUNCATE mode, stamps the same whether a program
    // has it open or not: one that keeps it open between two commits only
    // sometimes takes no new copy each time.
    {
        using seabass::infrastructure::FileHolders;
        const fs::path m = root / "empty journal" / "m.db";
        fs::create_directories(m.parent_path());
        std::ofstream(m, std::ios::binary) << std::string(4096, 'd');
        bool same = true;
        for (const std::string &journal : {std::string(), std::string(20, 'j')}) {
            std::ofstream(pathToUtf8(m) + "-journal", std::ios::binary | std::ios::trunc) << journal;
            std::optional<FileHolders> answer;
            seabass::infrastructure::whoHasOpenForTesting() = [&answer](const std::string &) { return answer; };
            const StickDatabaseStamp free = StickDatabaseStamp::ofRead(m);
            answer = FileHolders{FileHolders::Answer::Others, {{4242, "Engine DJ"}}};
            if (!(StickDatabaseStamp::ofRead(m) == free)) {
                std::cerr << "FAILED: case 5f, a journal of " << journal.size()
                          << " bytes stamps otherwise while a program has it open\n";
                same = false;
            }
            seabass::infrastructure::whoHasOpenForTesting() = nullptr;
        }
        assert(same && "a journal its first bytes hold whole stamps the same, held or not");
        fs::remove_all(m.parent_path());
        std::cout << "case 5f (a journal its first bytes hold whole) OK\n";
    }

    // Case 6: a database written to during every try says so, not that the
    // temporary folder may be full (#371).
    {
        const fs::path library = root / "changing";
        fs::create_directories(library / "Database2");
        fs::copy_file(db, library / "Database2" / "m.db");
        const fs::path beside = library / "Database2" / "m.db-wal";
        int written = 0;
        StickReadSnapshots::copyHookForTesting() = [&] {
            std::ofstream(beside, std::ios::binary | std::ios::app) << "more";
            ++written;
        };
        std::string said;
        try {
            const StickDatabaseRead read = StickDatabaseRead::engine(pathToUtf8(library));
        } catch (const std::exception &e) {
            said = e.what();
        }
        StickReadSnapshots::copyHookForTesting() = nullptr;
        std::cout << "  case 6 said: " << said << "\n";
        assert(written == 5);
        assert(said.find("something kept writing to it. Try again when that is done.") != std::string::npos);
        assert(said.find("full?") == std::string::npos);
        std::cout << "case 6 (a database that keeps changing says so) OK\n";
    }

    // Case 7: a journal that cannot be looked at: no copy, as for a -wal.
    {
        using namespace seabass::infrastructure;
        const fs::path db = root / "unlooked" / "m.db";
        fs::create_directories(db.parent_path());
        std::ofstream(db) << "x";
        if (seabass::testing::makeUnlookable(root / "unlooked" / "m.db-journal")) {
            bool threw = false;
            try {
                const DatabaseReadCopy copy(db, fs::path("Database2") / "m.db");
            } catch (const std::exception &) {
                threw = true;
            }
            assert(threw && "a copy without its journal is not made");
            std::cout << "case 7 (a journal that cannot be looked at) OK\n";
        }
    }

    // Case 8: beside a save of Seabass's own, a file that cannot be looked
    // at for a moment (a -journal on its way out, on Windows) is tried
    // again rather than failing the read, and the copy is then taken
    // (#422 with #371). With no save of ours, a file that stays that way
    // says its files could not be looked at, after the last try. A
    // symlink loop makes the look fail without touching permissions;
    // POSIX only, as in case 3.
#if !defined(_WIN32)
    {
        const fs::path library = root / "unlooked-beside-save";
        fs::create_directories(library / "Database2");
        const fs::path copied = library / "Database2" / "m.db";
        fs::copy_file(db, copied);
        const fs::path journal = library / "Database2" / "m.db-journal";
        const fs::path relative = fs::path("Database2") / "m.db";
        int asked = 0;
        pauseForOwnWrite() = [&](const std::string &, std::chrono::milliseconds) {
            ++asked;
            return true;
        };
        // The first try sees the -journal turn unlookable while it copies,
        // the second sees it go; the third finds the database still.
        int tries = 0;
        StickReadSnapshots::copyHookForTesting() = [&] {
            ++tries;
            if (tries == 1) {
                fs::create_symlink("m.db-journal", journal);
            } else if (tries == 2) {
                fs::remove(journal);
            }
        };
        std::shared_ptr<const DatabaseReadCopy> copy;
        std::string said;
        try {
            copy = StickReadSnapshots::instance().snapshotOf(copied, relative);
        } catch (const std::exception &e) {
            said = e.what();
        }
        StickReadSnapshots::copyHookForTesting() = nullptr;
        std::cout << "  case 8 said: " << said << " after " << tries << " tries" << std::endl;
        assert(said.empty() && "beside our own save a failed look is tried again");
        // Case 2's row is in the database by now.
        assert(copy && trackCountReadOnly(copy->path()) == 4 && "and the copy is then taken");
        assert(tries == 3 && asked >= 3 && "one try at a time, asking each time whether the save still writes");
        copy.reset();
        StickReadSnapshots::instance().forget();

        pauseForOwnWrite() = nullptr;
        fs::create_symlink("m.db-journal", journal);
        tries = 0;
        StickReadSnapshots::copyHookForTesting() = [&] { ++tries; };
        said.clear();
        try {
            copy = StickReadSnapshots::instance().snapshotOf(copied, relative);
        } catch (const StickDatabaseChanging &) {
            said = "changing";
        } catch (const std::exception &e) {
            said = e.what();
        }
        StickReadSnapshots::copyHookForTesting() = nullptr;
        fs::remove(journal);
        std::cout << "  case 8 without a save said: " << said << " after " << tries << " tries\n";
        assert(!copy && said == "its files could not be looked at" && tries == 5
               && "with no save of ours a look that keeps failing fails the read, after the last try");
        StickReadSnapshots::instance().forget();
        std::cout << "case 8 (a failed look beside our own save is tried again, then the copy is taken) OK\n";
    }
#endif

    fs::remove_all(root);
    return 0;
}
