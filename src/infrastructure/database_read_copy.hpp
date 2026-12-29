// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

#include "application/ports/cancellation_token.hpp"
#include "infrastructure/file_holders.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/absence_check.hpp"
#include "infrastructure/paths/shared_read_stream.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stale_leftovers.hpp"
#include "infrastructure/stick_job_gate.hpp"
#include "infrastructure/undo_fingerprint.hpp"
#include "infrastructure/unreadable_for_testing.hpp"
#include "infrastructure/system/process_liveness.hpp"
#include "infrastructure/paths/file_times.hpp"

namespace seabass::infrastructure
{

// A database on the stick read without touching the stick (#105).
//
// A WAL-mode SQLite database cannot be read read-only without writing its
// -shm: SQLite keeps the WAL's index there and updates it on every read
// (measured on a copy of the fixture: one lookup gave the stick's
// exportLibrary.db-shm a new modification time). Such a database is read
// from a copy of it and its -wal, made in the temporary folder
// (std::filesystem::temp_directory_path(), where FormatWriteSession puts
// its scratch copies too): the copy holds every committed row, and
// SQLite rebuilds the -shm next to the copy. The folder goes with the
// object.
//
// A copy always has a -wal beside it, an empty one when the stick has
// none: Apple's own SQLite (/usr/lib/libsqlite3, 3.51; the Mac build
// bundles stock SQLite instead, but a read-only open elsewhere may meet
// Apple's) refuses a
// read-only connection to a WAL-mode database whose -wal does not exist,
// "unable to open database file" at the first statement, where upstream
// SQLite, so Linux and Windows, makes the -wal itself. A -wal with no
// frames in it reads as no change: the copy answers from its pages alone.
//
// Folders are named ReadCopyPrefix + the owning process's pid and start
// id + a serial. One left behind by a crash is removed by
// removeStaleReadCopies() once its owner is gone (isProcessAlive(), the
// edit locks' test), so a copy another running Seabass is reading is
// never taken from it, however long ago it was made. A folder whose name
// carries no owner (an older build's) goes by age instead: older than
// this process.

inline constexpr const char *ReadCopyPrefix = "seabass-catalog-read-";

// How many read copies this process has made: each is a whole database
// copied, so a test counts them the way WorkCounters counts opens.
inline std::atomic<std::uint64_t> &readCopiesMade()
{
    static std::atomic<std::uint64_t> made{0};
    return made;
}

// When this process first asked: every read copy it makes is newer.
inline std::filesystem::file_time_type readCopiesSince()
{
    static const auto since = std::filesystem::file_time_type::clock::now();
    return since;
}

// Whether `db`, a plain (unencrypted) SQLite file, is in WAL mode: the
// header's file format write and read versions (bytes 18 and 19) are 2
// for WAL, 1 for a rollback journal. An encrypted database (SQLCipher,
// OneLibrary's exportLibrary.db) has its header encrypted and cannot be
// told this way: its caller copies it always.
inline bool isWalModeSqlite(const std::filesystem::path &db)
{
    std::ifstream in(db, std::ios::binary);
    char header[20] = {};
    if (!in.read(header, sizeof header)) {
        return false;
    }
    return header[18] == 2 || header[19] == 2;
}

// Whether `db` is a plain SQLite file with a rollback journal: both
// versions 1. False for WAL mode and for a header that cannot be read as
// a plain one (encrypted, or no file).
inline bool isRollbackModeSqlite(const std::filesystem::path &db)
{
    std::ifstream in(db, std::ios::binary);
    char header[20] = {};
    if (!in.read(header, sizeof header) || std::string_view(header, 16) != std::string_view("SQLite format 3\0", 16)) {
        return false;
    }
    return header[18] == 1 && header[19] == 1;
}

// "<pid>-<start id>-" after ReadCopyPrefix: this process's part of a
// read copy's folder name.
inline std::string readCopyOwnerTag()
{
    return std::to_string(system::currentPid()) + "-" + std::to_string(system::currentProcessStartId()) + "-";
}

// The owner a folder name carries, as {pid, start id}; false for a name
// that carries none (a folder an older build made).
inline bool readCopyOwner(const std::string &afterPrefix, std::int64_t &pid, std::uint64_t &startId)
{
    const auto firstDash = afterPrefix.find('-');
    const auto secondDash = firstDash == std::string::npos ? std::string::npos : afterPrefix.find('-', firstDash + 1);
    const auto thirdDash = secondDash == std::string::npos ? std::string::npos : afterPrefix.find('-', secondDash + 1);
    // Owner-tagged names have four parts (pid, start id, clock, serial);
    // an older build's had two (clock, serial).
    if (thirdDash == std::string::npos) {
        return false;
    }
    try {
        std::size_t used = 0;
        pid = std::stoll(afterPrefix.substr(0, firstDash), &used);
        if (used != firstDash) {
            return false;
        }
        startId = std::stoull(afterPrefix.substr(firstDash + 1, secondDash - firstDash - 1), &used);
        return used == secondDash - firstDash - 1;
    } catch (const std::exception &) {
        return false;
    }
}

// Never throws: main() calls it.
inline void removeStaleReadCopies(const LeftoverRemover &remove = removeWholeTree) noexcept
{
    namespace fs = std::filesystem;
    const auto since = readCopiesSince();
    const auto isStale = [since](const fs::directory_entry &entry, const std::string &name) {
        const std::string_view prefix = ReadCopyPrefix;
        std::error_code ec;
        if (name.rfind(prefix, 0) != 0 || !entry.is_directory(ec)) {
            return false;
        }
        std::int64_t pid = 0;
        std::uint64_t startId = 0;
        if (readCopyOwner(name.substr(prefix.size()), pid, startId)) {
            return !system::isProcessAlive(pid, startId);
        }
        const auto written = entry.last_write_time(ec);
        return !ec && written < since;
    };
    std::error_code ec;
    removeStaleEntries(fs::temp_directory_path(ec), isStale, remove);
}

// A file beside a database that could not be looked at as it was copied.
// Beside a save of Seabass's own it may be on its way out, so the read
// cache tries again (StickReadSnapshots).
class StickFileUnlookable : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

class DatabaseReadCopy
{
public:
    // Copies `db` and its -wal, when there is one, to `relative` (the
    // database's path below its catalog folder, "Database2/m.db") inside
    // a fresh folder. Throws when the copy cannot be made.
    DatabaseReadCopy(const std::filesystem::path &db, const std::filesystem::path &relative)
    {
        namespace fs = std::filesystem;
        readCopiesSince();
        static std::atomic<unsigned> serial{0};
        m_root = fs::temp_directory_path()
            / (std::string(ReadCopyPrefix) + readCopyOwnerTag()
               + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-"
               + std::to_string(serial++));
        m_path = m_root / relative;
        readCopiesMade().fetch_add(1, std::memory_order_relaxed);
        try {
            fs::create_directories(m_path.parent_path());
            // The -wal first, the database last: a checkpoint between the
            // two copies moves pages the copied -wal still holds into the
            // database, which reads the same; the other way round, a
            // checkpoint that restarts the -wal would lose them (#110).
            fs::path wal = db;
            wal += "-wal";
            fs::path walCopy = m_path;
            walCopy += "-wal";
            // Only a -wal that is not there is "no -wal". A look that
            // fails (status() reports not_found with `ec` set, so the type
            // is what tells), or something else under the name, is not:
            // an empty -wal in its place would lose the rows only the
            // stick's -wal holds.
            std::error_code ec;
            // A -wal on its way out reads as not there under MinGW's
            // library: checked with Windows, a refused one is a look that
            // failed, and one made again between the looks is looked at
            // again (#217).
            // Asked again after 1, 2, 4 ... 32 ms, as askSidecar() waits out
            // a sidecar in the middle of changing: 63 ms at most, and only
            // when the name changed between the two looks. A GUI-thread read
            // that only asks whether a copy is ready (mayCopy false) never
            // makes one, so never waits here.
            fs::file_status walStatus = fs::status(wal, ec);
            absenceAsWindowsSaysIt(wal, ec);
            for (const int waitMs : {1, 2, 4, 8, 16, 32}) {
                if (ec != std::errc::resource_unavailable_try_again) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(waitMs));
                ec.clear();
                walStatus = fs::status(wal, ec);
                absenceAsWindowsSaysIt(wal, ec);
            }
            if (ec && ec != std::errc::no_such_file_or_directory) {
                walStatus = fs::file_status(fs::file_type::none);
            }
            if (walStatus.type() == fs::file_type::regular) {
                fs::copy_file(wal, walCopy);
            } else if (walStatus.type() != fs::file_type::not_found) {
                if (ec) {
                    throw StickFileUnlookable("could not look for " + pathToUtf8(wal) + ": " + ec.message());
                }
                throw std::runtime_error("could not look for " + pathToUtf8(wal) + ": not a file");
            } else if (!isRollbackModeSqlite(db) && !std::ofstream(walCopy, std::ios::binary)) {
                // Not beside a database with a rollback journal (copied
                // for its pending journal, see readWritesBeside()), which
                // a -wal would put in WAL mode.
                throw std::runtime_error("could not make " + pathToUtf8(walCopy));
            }
            // A pending journal goes with it: without it the copy would be
            // the pages a save left half written. settleReadCopy() rolls
            // it back, in the copy.
            //
            // Not asked of Windows as the -wal is: a journal on its way out
            // belongs to a transaction that has committed, and is left out
            // under every library alike (MSVC's answers permission_denied,
            // MinGW's "no such file", both false here). One a later
            // transaction makes changes the stamp, and the copy is taken
            // again (#217).
            fs::path journal = db;
            journal += "-journal";
            // Any other look that fails leaves no copy, as for the -wal.
            const fs::file_status journalStatus = fs::status(journal, ec);
            if (journalStatus.type() == fs::file_type::regular) {
                fs::path journalCopy = m_path;
                journalCopy += "-journal";
                fs::copy_file(journal, journalCopy);
            } else if (!fs::status_known(journalStatus) && ec != std::errc::permission_denied) {
                throw StickFileUnlookable("could not look for " + pathToUtf8(journal) + ": " + ec.message());
            }
            fs::copy_file(db, m_path);
            // copy_file() brings the mode along, and a file that is
            // read-only on the stick could not be settled.
            for (const char *suffix : {"", "-wal", "-journal"}) {
                fs::path copied = m_path;
                copied += suffix;
                if (fs::exists(copied, ec)) {
                    fs::permissions(copied, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::add, ec);
                }
            }
        } catch (...) {
            std::error_code ec;
            fs::remove_all(m_root, ec);
            throw;
        }
    }
    ~DatabaseReadCopy()
    {
        std::error_code ec;
        std::filesystem::remove_all(m_root, ec);
    }
    DatabaseReadCopy(const DatabaseReadCopy &) = delete;
    DatabaseReadCopy &operator=(const DatabaseReadCopy &) = delete;

    // The folder the copy is in, standing for the catalog folder.
    const std::filesystem::path &root() const { return m_root; }
    const std::filesystem::path &path() const { return m_path; }

private:
    std::filesystem::path m_root;
    std::filesystem::path m_path;
};

// Whether a read-only connection to `db` would write beside it: a
// WAL-mode database (the first connection truncates and rebuilds the
// -shm, and makes a -wal when there is none), or any database with a -wal
// beside it, which SQLite opens in WAL mode whatever the header says. Also
// one with a -journal beside it: a read-only connection cannot read past
// a hot journal, and one that can write rolls it back. Recovering one on
// the stick is the readers' own step (recoverEnginePendingJournals(),
// which keeps a copy first), never a side effect of a read. A database
// with a rollback journal and nothing beside it is read without a write
// (#110).
inline bool readWritesBeside(const std::filesystem::path &db)
{
    std::error_code ec;
    std::filesystem::path wal = db;
    wal += "-wal";
    std::filesystem::path journal = db;
    journal += "-journal";
    // A sidecar on its way out still counts: under MinGW's library it read
    // as not there, so it is checked with Windows (#217).
    if (isWalModeSqlite(db) || existsAsWindowsSaysIt(wal, ec) || ec) {
        return true;
    }
    return existsAsWindowsSaysIt(journal, ec) || ec;
}

// Makes a fresh read copy of a plain SQLite database a database with a
// rollback journal and nothing beside it: the -wal folded in, a pending
// journal rolled back, in the copy (sqlite_settle_copy.cpp). Its readers
// open it read-only (openEngineForReading()), which cannot roll a journal
// back, and none of them then changes a file the others are reading. Does
// nothing to an encrypted database (OneLibrary's), whose readers all open
// it read-only. Throws when it cannot be done.
void settleReadCopy(const std::filesystem::path &copy);

// What one try of settleSidecarsInPlace() met.
struct SettleTry
{
    // Another program had it locked, or it could not be read or was not to
    // be: to try again. An open that is refused is none of these.
    bool busy = false;
    // SQLite got past the lock, so what changed may be its own work, also
    // where it refused: it rolls a journal back before it reads, and it
    // removes the log of a database it cannot read as it closes that.
    bool mayHaveWritten = false;
};

// Folds what the -wal beside the database `db` holds into it (the -wal
// stays, empty) and rolls back a hot -journal, in place, as SQLite does
// on its next open; an encrypted OneLibrary database with its key. False,
// and `why`, when SQLite refuses or a sidecar with content is still
// there after it. While another program has the database open nothing is
// folded at all. With `how` SQLite does not wait for that program's lock, so
// that the caller can look at the database between two tries. `mayRead` is
// asked when SQLite has the database open and before it reads or locks it:
// with a no it is closed again, and nothing was done. Not later: elsewhere
// than on Windows, looking at a file SQLite has locked drops the lock.
// `waitsForLog` is called once SQLite has let go of the database, right
// before a wait of up to 2 s for a log another program has at that moment.
bool settleSidecarsInPlace(const std::filesystem::path &db, std::string &why, SettleTry *how = nullptr,
                           const std::function<bool()> &mayRead = {}, const std::function<void()> &waitsForLog = {});
// A -wal or -journal beside a database with anything in it SQLite would
// act on: a -wal with any bytes, a -journal with its header.
bool sidecarHasContent(const std::filesystem::path &sidecar);
// Whether `sidecar` still has content once SQLite let go of the database:
// one another program has open is waited for up to 2 s, while it holds
// content and that program has it. `waits` is called before the first wait.
bool sidecarStillHoldsContent(const std::filesystem::path &sidecar, const std::function<void()> &waits = {});

// What a database on the stick and the files beside it look like, for
// telling whether a copy of it is still the database. Every commit to a
// WAL-mode database grows its -wal or, once a checkpoint has emptied it,
// restarts it under new salts and a new checkpoint sequence in its first
// 32 bytes; a checkpoint changes the database's own pages, and with them
// its header (the first 100 bytes, the file change counter at 24 among
// them); a save in rollback mode leaves or takes a -journal. Sizes and
// times are compared too, but are not relied on: FAT keeps a time to two
// seconds. Known gap: a -wal SQLite restarts without shrinking, written
// again to the same size within one such step, changes neither size nor
// time, and only its header tells; a commit after that in the same step
// changes nothing here. Neither does one that leaves page 1 as it was, when
// its log is folded in and gone again before the next look: any save of
// OneLibrary may be one. While the time is that new, the read copies are
// compared by their whole content too (StickReadSnapshots, #505).
// A file that could not be looked at (File::looked) equals no other, not
// even itself, and is not taken for one that is not there.
struct StickDatabaseStamp
{
    struct File
    {
        bool present = false;
        std::uintmax_t size = 0;
        std::filesystem::file_time_type modified{};
        std::string head;
        // False when `head` could not be read (another program holds the
        // file with no sharing, #271). Such a stamp equals none, not even
        // itself: two reads that fail the same way say nothing about
        // whether the file changed.
        bool headRead = true;
        // False when even whether it is there, its size or its time could
        // not be learned (an I/O error, a stick going away). Such a file
        // is not taken for absent, and its stamp equals none, as above.
        bool looked = true;

        bool operator==(const File &other) const
        {
            return headRead && other.headRead && head == other.head && sameSizeAndTime(other);
        }
        // For a file that was held while it was stamped: what could not be
        // read is left out, and its size and time decide.
        bool sameAsFarAsRead(const File &other) const
        {
            return sameSizeAndTime(other) && (!headRead || !other.headRead || head == other.head);
        }

    private:
        bool sameSizeAndTime(const File &other) const
        {
            return looked && other.looked && present == other.present && size == other.size
                && modified == other.modified;
        }
    };
    File db;
    File wal;
    File journal;

    bool operator==(const StickDatabaseStamp &) const = default;
    bool sameAsFarAsRead(const StickDatabaseStamp &other) const
    {
        return db.sameAsFarAsRead(other.db) && wal.sameAsFarAsRead(other.wal) && journal.sameAsFarAsRead(other.journal);
    }

    static File fileStamp(const std::filesystem::path &file, std::size_t headBytes)
    {
        File out;
        std::error_code ec;
        // As it was when the stamp began, as readWhileOpen() asks.
        const bool held = headBytes > 0 && unreadableForTesting(pathToUtf8(file));
        // Prefixed, since Windows calls a file past MAX_PATH not there.
        const std::filesystem::path asked = seabass::infrastructure::longPathSafe(file);
        const std::filesystem::file_status status = std::filesystem::status(asked, ec);
        if (status.type() == std::filesystem::file_type::not_found) {
            return out;
        }
        if (ec || status.type() == std::filesystem::file_type::none) {
            out.looked = false;
            return out;
        }
        if (!std::filesystem::is_regular_file(status)) {
            return out;
        }
        out.present = true;
        out.size = std::filesystem::file_size(asked, ec);
        if (ec) {
            out.looked = false;
            return out;
        }
        out.modified = seabass::infrastructure::lastWriteTime(asked, ec);
        if (ec) {
            out.looked = false;
            return out;
        }
        if (headBytes == 0) {
            return out;
        }
        // Shared for deleting too: asked again and again while another
        // program has the file open and may be writing it (#520).
        seabass::infrastructure::SharedReadStream in(asked);
        const bool opened = static_cast<bool>(in);
        std::string head(headBytes, '\0');
        in.read(head.data(), static_cast<std::streamsize>(headBytes));
        // At least as many bytes as it had, up to headBytes: a refused read
        // gives fewer and sets no bad bit with every stream (SharedReadStream
        // on Windows ends it as the end of the file). More where it grew.
        const auto expected = static_cast<std::streamsize>(std::min<std::uintmax_t>(headBytes, out.size));
        out.headRead = opened && !in.bad() && !held && in.gcount() >= expected;
        if (!out.headRead) {
            return out;
        }
        head.resize(static_cast<std::size_t>(in.gcount()));
        out.head = std::move(head);
        return out;
    }

    static StickDatabaseStamp of(const std::filesystem::path &db)
    {
        std::filesystem::path wal = db;
        wal += "-wal";
        std::filesystem::path journal = db;
        journal += "-journal";
        return {fileStamp(db, 100), fileStamp(wal, 32), fileStamp(journal, 32)};
    }

    // Past this a file another program has open keeps its first bytes in
    // ofRead(): a page does not wait on its hash.
    static constexpr std::uintmax_t HeldWholeBudget = 32u << 20;

    // As of(), for a read that shows what it read (#522): the read copies,
    // the catalog cache. On FAT and exFAT under Windows a program that has
    // a file open writes it without moving its time until it lets go
    // (mayTrustTimeOf(), #520). A commit in rollback mode still changes the
    // database's first bytes (its change counter), but a WAL commit after
    // the -wal started over leaves the -wal's size and first bytes as they
    // were, and a write inside export.pdb leaves its size and first page.
    // So while another program has one of those open, or that can't be
    // told, it is stamped by all of its content: a -wal is a few MB, a
    // journal less, export.pdb ~1 ms a MB. The database itself never is: a
    // whole m.db can be hundreds of MB, read at every read. Not past
    // HeldWholeBudget either. Off Windows nobody has it, as Windows would
    // say, and this is of(). Not for a save's comparisons, which have
    // their own (stampCatalog(), ContentStamp).
    static StickDatabaseStamp ofRead(const std::filesystem::path &db)
    {
        StickDatabaseStamp stamp = of(db);
        // A library file that is not SQLite: export.pdb.
        const bool sqlite = db.extension() != ".pdb" && db.extension() != ".PDB";
        for (const auto &[member, suffix] : {std::pair{&StickDatabaseStamp::db, ""}, std::pair{&StickDatabaseStamp::wal, "-wal"},
                                             std::pair{&StickDatabaseStamp::journal, "-journal"}}) {
            File &is = stamp.*member;
            // Nor one its first bytes already hold whole, such as a journal
            // emptied after a commit: its stamp then stays the same whether
            // its holder keeps it open between two commits or not.
            if ((sqlite && member == &StickDatabaseStamp::db) || !is.looked || !is.present || !is.headRead
                || is.size <= is.head.size() || is.size > HeldWholeBudget) {
                continue;
            }
            std::filesystem::path file = db;
            file += suffix;
            if (mayTrustTimeOf(pathToUtf8(file))) {
                continue;
            }
            // Where it can't be read whole, its first bytes stand, as before.
            if (auto whole = undoWholeHashOfFile(file)) {
                is.head = "whole:" + *whole;
            }
        }
        return stamp;
    }
};

// No copy could be taken: the database was written to during every try.
class StickDatabaseChanging : public std::runtime_error
{
public:
    StickDatabaseChanging() : std::runtime_error("it kept changing while it was copied") {}
};

// Asked by a read that needs a copy of a database, with its path: whether
// Seabass itself writes that stick now, after waiting up to `pause` while it
// does (PrefetchRegistry::pauseWhileWritten(), #371). Throws
// OperationCancelled when the read is over. Set before any thread reads.
inline std::function<bool(const std::string &database, std::chrono::milliseconds pause)> &pauseForOwnWrite()
{
    static std::function<bool(const std::string &, std::chrono::milliseconds)> pause;
    return pause;
}

// The read copies of the stick's databases: one per database, shared by
// the reads that only read, until the database changes (#110). A scan's
// count, catalog, cue and cover stages, Library Health's checks and a
// Browse page's rows read one copy between them, not one each.
//
// Every read compares the stick's files with the stamp the copy was taken
// at (StickDatabaseStamp) and takes a new copy when they differ: a copy is
// never older than the last commit to the stick, whoever made it, during
// one of Seabass's own saves too. forget() drops them; the app calls it
// for a stick when a write to it ends, and for all when the sticks change,
// so none outlives them. A read still holding a dropped copy keeps it until
// it is done; it is not handed out again.
//
// While the stamp's time may hide a write (timeMayHideAWrite(): FAT keeps
// two seconds, #505), the stick's files are read whole and compared with
// what was copied, by hash. They are read as plain files, so nothing is
// made beside them. This ends HidesAWriteFor after the stamp was first
// seen, by a clock that only runs forward: whatever is written later has
// another time, also where the file's time is ahead of the computer's (all
// but Undo, which sets a time back, and drops the copies as it ends). The
// first look after that compares once more, and from then on the stamp
// tells. So it costs a read of the database for each read of it in those
// seconds and one after, mostly from the system's memory, as the copy was
// read a moment before; reads that wait for each other share one.
// A save's own reads of what it writes never come here (ReadFor::Writing
// in StickDatabaseRead): they read the live file.
//
// The stamp is StickDatabaseStamp::ofRead(): while another program has
// the -wal open, whose writes may leave its time, size and first bytes as
// they were (#522), the -wal is stamped by all of its content, at every
// look, for as long as that program has it.
//
// A copy is taken -wal first and database last (DatabaseReadCopy), so a
// checkpoint between the two leaves pages in both, which reads the same,
// and is compared with the stamp taken before it: a commit while it was
// taken changes the stamp, and it is taken again. It is taken outside the
// lock: a read that only asks whether one is ready (mayCopy false, a row
// on the GUI thread) and forget() never wait for a copy, or for a
// comparison: such a read gets the copy by the stamp alone.
// Two reads that need the same copy share the one being made.
//
// Beside one of Seabass's own saves a copy is tried for as long as the save
// writes, with a pause between two tries as long as the last one took
// (pauseForOwnWrite()): a save in the background changes the database for
// minutes, and is no reason for a page to fail (#371).
class StickReadSnapshots
{
public:
    using Clock = std::chrono::steady_clock;
    // Two of FAT's steps, as timeMayHideAWrite() counts.
    static constexpr std::chrono::seconds HidesAWriteFor{4};

    static StickReadSnapshots &instance()
    {
        static StickReadSnapshots snapshots;
        return snapshots;
    }

    // The copy of `db` to read, `relative` its path below its catalog
    // folder. Made when there is none still good, unless `mayCopy` is
    // false: then nullptr, at once. Throws when it cannot be made.
    std::shared_ptr<const DatabaseReadCopy> snapshotOf(const std::filesystem::path &db,
                                                       const std::filesystem::path &relative, bool mayCopy = true)
    {
        using std::chrono::milliseconds;
        const auto written = [&](milliseconds pause) {
            return mayCopy && pauseForOwnWrite() && pauseForOwnWrite()(pathToUtf8(db), pause);
        };
        for (;;) {
            const bool before = written(milliseconds(0));
            const auto began = std::chrono::steady_clock::now();
            try {
                return trySnapshotOf(db, relative, mayCopy, before ? 1 : 5);
            } catch (const StickDatabaseChanging &) {
                // Between two tries nothing is claimed: another read may
                // take the copy, and the save may have the disk.
                const auto took =
                    std::chrono::duration_cast<milliseconds>(std::chrono::steady_clock::now() - began);
                if (!written(std::max(took, milliseconds(100))) && !before) {
                    throw;
                }
            }
        }
    }

private:
    std::shared_ptr<const DatabaseReadCopy> trySnapshotOf(const std::filesystem::path &db,
                                                          const std::filesystem::path &relative, bool mayCopy,
                                                          int attempts)
    {
        const std::string key = pathToUtf8(db.lexically_normal()) + '\x1f' + pathToUtf8(relative);
        const Clock::time_point asked = now();
        // Not later than `before` was taken: its time is at least that old.
        Clock::time_point seen = asked;
        StickDatabaseStamp before = StickDatabaseStamp::ofRead(db);
        // Whether a write from here on may leave `before` as it is: asked
        // when it is taken, as a slow stick's copy outlasts the answer.
        bool mayHide = timeMayHide(before);
        const auto lookAgain = [&] {
            seen = now();
            before = StickDatabaseStamp::ofRead(db);
            mayHide = timeMayHide(before);
        };
        std::optional<Snapshot> unsure;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            for (;;) {
                const auto found = m_snapshots.find(key);
                const bool same = found != m_snapshots.end() && found->second.stamp == before;
                // Compared whole since this read asked is good for it too.
                if (same && (!found->second.whole || !mayCopy || found->second.compared >= asked)) {
                    return found->second.copy;
                }
                if (!mayCopy) {
                    return nullptr;
                }
                if (m_copying.count(key) == 0) {
                    if (same) {
                        unsure = found->second;
                    }
                    break;
                }
                // Another read is taking this copy: it is likely the one
                // wanted, so wait for it rather than take a second.
                m_copied.wait(lock);
                lookAgain();
            }
            m_copying.emplace(key, false);
        }
        const auto done = [this, &key]() {
            const std::lock_guard<std::mutex> lock(m_mutex);
            m_copying.erase(key);
            m_copied.notify_all();
        };
        try {
            if (unsure) {
                const Clock::time_point began = now();
                if (wholeOf(db) == unsure->whole) {
                    {
                        const std::lock_guard<std::mutex> lock(m_mutex);
                        const auto kept = m_snapshots.find(key);
                        if (kept != m_snapshots.end() && kept->second.copy == unsure->copy) {
                            kept->second.compared = began;
                            if (began - unsure->seen >= HidesAWriteFor) {
                                kept->second.whole.reset();
                            }
                        }
                    }
                    done();
                    return unsure->copy;
                }
                lookAgain();
            }
            bool looked = true;
            std::exception_ptr unlooked;
            for (int attempt = 0; attempt < attempts; ++attempt) {
                std::shared_ptr<const DatabaseReadCopy> copy;
                unlooked = nullptr;
                try {
                    copy = std::make_shared<const DatabaseReadCopy>(db, relative);
                } catch (const std::filesystem::filesystem_error &e) {
                    // A journal removed, or the database replaced, between
                    // looking and copying is a change like any other.
                    if (e.code() != std::errc::no_such_file_or_directory || StickDatabaseStamp::ofRead(db) == before) {
                        throw;
                    }
                } catch (const StickFileUnlookable &) {
                    // No copy: beside a save of ours the next try may
                    // find the file gone.
                    unlooked = std::current_exception();
                }
                if (copyHookForTesting()) {
                    copyHookForTesting()();
                }
                const Clock::time_point lookedAgain = now();
                const StickDatabaseStamp after = StickDatabaseStamp::ofRead(db);
                const bool afterMayHide = timeMayHide(after);
                looked = after.db.looked && after.wal.looked && after.journal.looked;
                bool good = copy && after == before;
                Snapshot made{copy, after, std::nullopt, seen, {}};
                if (good && mayHide) {
                    // A commit while it was copied may show in neither
                    // stamp. Before the copy is settled, which changes it.
                    made.whole = wholeOf(copy->path());
                    made.compared = now();
                    good = made.whole && wholeOf(db) == made.whole;
                }
                if (good) {
                    settleReadCopy(copy->path());
                    {
                        const std::lock_guard<std::mutex> lock(m_mutex);
                        // Not kept past a forget() made while it was taken.
                        if (!m_copying[key]) {
                            m_snapshots[key] = std::move(made);
                        }
                    }
                    done();
                    return copy;
                }
                before = after;
                mayHide = afterMayHide;
                seen = lookedAgain;
            }
            // Beside a save of Seabass's own (one attempt at a time) a file
            // may be on its way out as it is looked at: tried again then.
            if (!looked && attempts > 1) {
                throw std::runtime_error("its files could not be looked at");
            }
            // The copy's own look failed where the stamp's did not: its
            // error says more than "kept changing".
            if (unlooked && attempts > 1) {
                std::rethrow_exception(unlooked);
            }
            throw StickDatabaseChanging();
        } catch (...) {
            done();
            throw;
        }
    }

public:
    // The copies of the databases `which` says yes to dropped, every one
    // without it (a read still holding one keeps it until done).
    void forget(const std::function<bool(const std::string &database)> &which = {})
    {
        const auto meant = [&which](const std::string &key) { return !which || which(key.substr(0, key.find('\x1f'))); };
        const std::lock_guard<std::mutex> lock(m_mutex);
        std::erase_if(m_snapshots, [&](const auto &entry) { return meant(entry.first); });
        for (auto &[key, forgotten] : m_copying) {
            forgotten = forgotten || meant(key);
        }
    }

    // Tests: the clock HidesAWriteFor is counted by. Set before any thread
    // reads.
    static std::function<Clock::time_point()> &clockForTesting()
    {
        static std::function<Clock::time_point()> clock;
        return clock;
    }

    // Called between taking a copy and checking it, outside the lock: a
    // test makes a copy slow with it.
    static std::function<void()> &copyHookForTesting()
    {
        static std::function<void()> hook;
        return hook;
    }

private:
    // The SHA-256 of a database, its -wal and its -journal; empty for one
    // that is not there, or holds nothing.
    using Whole = std::array<std::string, 3>;

    struct Snapshot
    {
        std::shared_ptr<const DatabaseReadCopy> copy;
        StickDatabaseStamp stamp;
        // What was copied, while the stamp's time may hide a write.
        std::optional<Whole> whole;
        Clock::time_point seen;      // when the stamp was first there
        Clock::time_point compared;  // when the last comparison began
    };

    static Clock::time_point now() { return clockForTesting() ? clockForTesting()() : Clock::now(); }

    static bool timeMayHide(const StickDatabaseStamp &stamp)
    {
        const auto may = [](const StickDatabaseStamp::File &file) { return file.present && timeMayHideAWrite(file.modified); };
        return may(stamp.db) || may(stamp.wal) || may(stamp.journal);
    }

    // The database last, as it is copied. nullopt when a file cannot be read.
    static std::optional<Whole> wholeOf(const std::filesystem::path &db)
    {
        Whole whole;
        const std::array<const char *, 3> suffixes{"-wal", "-journal", ""};
        for (std::size_t i = 0; i < suffixes.size(); ++i) {
            std::filesystem::path file = db;
            file += suffixes[i];
            const StickDatabaseStamp::File is = StickDatabaseStamp::fileStamp(file, 0);
            if (!is.looked) {
                return std::nullopt;
            }
            if (!is.present || is.size == 0) {
                continue;
            }
            auto hash = undoWholeHashOfFile(file);
            if (!hash) {
                return std::nullopt;
            }
            whole[i] = std::move(*hash);
        }
        return whole;
    }

    std::mutex m_mutex;
    std::condition_variable m_copied;
    std::map<std::string, Snapshot> m_snapshots;
    // The databases being copied or compared, and whether forget() was
    // called for them since.
    std::map<std::string, bool> m_copying;
};

// What a read of a stick database is for: only reading, or a lookup a
// save makes of the library it is writing (the stick itself or its
// scratch copy), which must see what that save has just written.
enum class ReadFor {
    Reading,
    Writing,
};

// Called before a read opens a database on the stick, with its path: what
// it returns is kept until the read is over. The app has a save and its
// reads wait for each other with it (PrefetchRegistry::beginRead(), #271).
// Set before any thread reads. `stop`: set when a save starts to wait for
// the read, for one that can stop and be asked again (beginRead()'s); an
// empty token where the read finishes first.
using StickReadHold = std::function<std::shared_ptr<void>(const std::string &database, const application::CancellationToken &stop)>;
inline StickReadHold &stickReadHold()
{
    static StickReadHold hold;
    return hold;
}

// A read of a stick a restore is replacing right now (#342,
// StickJobGate::Job::readsRefused): its files are being overwritten, so
// what a read found would be neither the old library nor the new one.
// The message says what, why and what next.
class StickReadRefused : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

// Throws StickReadRefused when `path` is on a stick a restore, or a copy
// from another stick, is replacing; else does nothing. Not for their own
// check of what they wrote (StickJobGate::OwnReads).
inline void refuseReadDuringRestore(const std::filesystem::path &path)
{
    if (!StickJobGate::OwnReads::active() && StickJobGate::instance().readsRefused(path)) {
        const auto job = StickJobGate::instance().jobAt(path);
        throw StickReadRefused(job ? StickJobGate::readRefusalSentence(job->purpose) : StickJobGate::readRefusalSentence());
    }
}

// What every read of a stick database takes first: refused on a stick a
// restore is replacing (refuseReadDuringRestore), else stickReadHold()'s
// hold, kept until the read is over (empty when none is set).
inline std::shared_ptr<void> holdStickRead(const std::string &database,
                                           const application::CancellationToken &stop = application::CancellationToken())
{
    refuseReadDuringRestore(pathFromUtf8(database));
    return stickReadHold() ? stickReadHold()(database, stop) : nullptr;
}

// A database on the stick as one read opens it (#110): reading a stick
// does not change it. The stick's own file where a read-only open writes
// nothing beside it, else the read copy StickReadSnapshots shares, held
// for as long as this object lives. For a save's own lookups
// (ReadFor::Writing) always the live file, never a copy: the save writes
// it anyway.
//
// `root()` stands for the catalog folder (Engine Library, PIONEER), so a
// caller that opens the database by its folder (libdjinterop's
// load_database()) opens the copy by the copy's; the catalog's other
// files, audio and analysis files, are still found from the real folder.
// Where there is no plain database to copy, the real one is named and the
// open fails as it always did. An always-copied one that is not there
// throws, as does a copy that cannot be made, saying why.
class StickDatabaseRead
{
public:
    enum class Copy {
        WhenItWouldWrite,  // a plain SQLite file: readWritesBeside() decides
        Always,  // an encrypted one (OneLibrary's), whose header cannot say
    };
    // What a read that needs a copy does when none is ready: makes one, or
    // goes without (a row asking on the GUI thread), ready() false.
    enum class IfNoCopy {
        Make,
        GoWithout,
    };

    // `stop`: holdStickRead()'s, for a read held open long that can stop
    // when a save waits for it.
    StickDatabaseRead(const std::filesystem::path &catalogRoot, const std::filesystem::path &relative,
                      Copy when = Copy::WhenItWouldWrite, IfNoCopy ifNone = IfNoCopy::Make,
                      ReadFor purpose = ReadFor::Reading,
                      const application::CancellationToken &stop = application::CancellationToken())
        : m_root(catalogRoot)
        , m_file(catalogRoot / relative)
        , m_stickFile(m_file)
    {
        // Not even a save's own lookups: nothing on a stick being restored
        // is read, or written (StickJobGate refuses that open).
        refuseReadDuringRestore(m_file);
        if (purpose == ReadFor::Writing) {
            return;
        }
        m_hold = holdStickRead(pathToUtf8(m_file), stop);
        // Copied even when it is not there, so the copy throws: a caller
        // that opens the database read-write would make an empty one on
        // the stick in its place.
        std::error_code ec;
        if (when != Copy::Always && !(std::filesystem::is_regular_file(m_file, ec) && readWritesBeside(m_file))) {
            return;
        }
        try {
            m_copy = StickReadSnapshots::instance().snapshotOf(m_file, relative, ifNone == IfNoCopy::Make);
        } catch (const application::OperationCancelled &) {
            throw;
        } catch (const StickDatabaseChanging &) {
            throw std::runtime_error(pathToUtf8(m_file)
                                     + " could not be read: something kept writing to it. Try again when that is done.");
        } catch (const std::exception &e) {
            std::error_code tempEc;
            throw std::runtime_error("could not copy " + pathToUtf8(m_file)
                                     + " to read it without changing the stick (is "
                                     + pathToUtf8(std::filesystem::temp_directory_path(tempEc))
                                     + " full?): " + e.what());
        }
        if (!m_copy) {
            m_ready = false;
            return;
        }
        m_root = m_copy->root();
        m_file = m_copy->path();
        m_hold.reset();  // the stick's own file is closed again
    }

    // Engine's m.db below its Engine Library folder.
    static StickDatabaseRead engine(const std::string &engineLibraryPath, IfNoCopy ifNone = IfNoCopy::Make,
                                    ReadFor purpose = ReadFor::Reading,
                                    const application::CancellationToken &stop = application::CancellationToken())
    {
        return StickDatabaseRead(pathFromUtf8(engineLibraryPath), std::filesystem::path("Database2") / "m.db",
                                 Copy::WhenItWouldWrite, ifNone, purpose, stop);
    }

    // A database file named by itself, its folder standing for the catalog.
    static StickDatabaseRead file(const std::filesystem::path &db)
    {
        return StickDatabaseRead(db.parent_path(), db.filename());
    }

    const std::filesystem::path &root() const { return m_root; }
    const std::filesystem::path &path() const { return m_file; }
    std::string rootUtf8() const { return pathToUtf8(m_root); }
    std::string pathUtf8() const { return pathToUtf8(m_file); }
    // The stick's own file, copied or not: the one a message names.
    const std::filesystem::path &stickPath() const { return m_stickFile; }
    bool copied() const { return m_copy != nullptr; }
    // False only when IfNoCopy::GoWithout found no copy ready: nothing to read.
    bool ready() const { return m_ready; }

private:
    std::shared_ptr<void> m_hold;
    std::shared_ptr<const DatabaseReadCopy> m_copy;
    std::filesystem::path m_root;
    std::filesystem::path m_file;
    std::filesystem::path m_stickFile;
    bool m_ready = true;
};

}  // namespace seabass::infrastructure

