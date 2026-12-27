// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// What Undo Last Save sees of a file the last save wrote (#413), on copies
// of the fixture's real databases: what a player's play changes, what
// Seabass's own reading leaves alone, and the time rule for a database
// compared by its first page.

#include <sqlite3.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <initializer_list>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/file_clock.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/undo_fingerprint.hpp"
#include "infrastructure/unreadable_for_testing.hpp"
#include "folder_link.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using namespace seabass::infrastructure;
using Verdict = UndoFingerprintVerdict;

namespace
{
int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << "\n";
        ++failures;
    }
}

const char *said(Verdict v)
{
    switch (v) {
    case Verdict::Same: return "same";
    case Verdict::Changed: return "changed";
    case Verdict::CannotTell: return "cannot tell";
    case Verdict::Unreadable: return "unreadable";
    }
    return "?";
}

bool exec(const fs::path &db, const std::string &sql)
{
    sqlite3 *handle = nullptr;
    bool ok = sqlite3_open(pathToUtf8(db).c_str(), &handle) == SQLITE_OK;
    char *error = nullptr;
    ok = ok && sqlite3_exec(handle, sql.c_str(), nullptr, nullptr, &error) == SQLITE_OK;
    if (!ok) {
        std::cerr << "sql on " << pathToUtf8(db) << ": " << (error ? error : sqlite3_errmsg(handle)) << "\n";
    }
    sqlite3_free(error);
    sqlite3_close(handle);
    return ok;
}

std::string queryOne(const fs::path &db, const std::string &sql)
{
    sqlite3 *handle = nullptr;
    std::string out;
    if (sqlite3_open_v2(pathToUtf8(db).c_str(), &handle, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
        sqlite3_stmt *statement = nullptr;
        if (sqlite3_prepare_v2(handle, sql.c_str(), -1, &statement, nullptr) == SQLITE_OK
            && sqlite3_step(statement) == SQLITE_ROW) {
            const unsigned char *text = sqlite3_column_text(statement, 0);
            out = text ? reinterpret_cast<const char *>(text) : "";
        }
        sqlite3_finalize(statement);
    }
    sqlite3_close(handle);
    return out;
}

void write(const fs::path &file, const std::string &text)
{
    std::ofstream(file, std::ios::binary | std::ios::trunc) << text;
}

bool besideAny(const fs::path &db)
{
    for (const char *end : {"-wal", "-shm", "-journal"}) {
        fs::path p = db;
        p += end;
        if (fs::exists(p)) {
            return true;
        }
    }
    return false;
}

// A fresh copy of the fixture's Engine m.db (rollback mode), times kept.
fs::path engineCopy(const fs::path &fixture, const fs::path &scratch, const std::string &name)
{
    const fs::path dir = scratch / name / "Engine Library" / "Database2";
    fs::remove_all(scratch / name);
    fs::create_directories(dir);
    fs::copy_file(fixture / "engine" / "Database2" / "m.db", dir / "m.db");
    return dir / "m.db";
}

Verdict verdictOf(const UndoFingerprint &after, const fs::path &file)
{
    return compareUndoFingerprintWithFile(after, file);
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 3) {
        std::cerr << "usage: undo_fingerprint_test <fixture anonymized_library> <scratch>\n";
        return 2;
    }
    const fs::path fixture = pathFromUtf8(argv[1]);
    const fs::path scratch = pathFromUtf8(argv[2]);
    fs::create_directories(scratch);

    // 1. Engine's m.db is a rollback-journal database, as SQLite says it,
    //    so it is compared by its first page. Asking writes nothing beside it.
    {
        const fs::path db = engineCopy(fixture, scratch, "one");
        check(queryOne(db, "PRAGMA journal_mode;") == "delete", "1: SQLite says m.db is in rollback (delete) mode");
        const UndoFingerprint print = undoFingerprintOf(db);
        check(print.present && print.readable && print.kind == UndoFingerprintKind::FirstPage, "1: m.db is compared by its first page");
        check(!besideAny(db), "1: fingerprinting left no -wal, -shm or -journal");
        check(verdictOf(print, db) == Verdict::Same, "1: nothing changed: the same");
        std::cout << "case 1 (m.db: rollback mode, first page, nothing written beside it) OK\n";
    }

    // 2. A play (what an Engine player writes: play stamps, lastEditTime):
    //    changed. Also with the player's 2017 clock on the file.
    {
        const fs::path db = engineCopy(fixture, scratch, "two");
        const UndoFingerprint after = undoFingerprintOf(db);
        check(exec(db, "UPDATE Track SET isPlayed = 1, timeLastPlayed = 1766400000, lastEditTime = 1766400000 "
                       "WHERE id = (SELECT min(id) FROM Track);"),
              "2: a play written");
        check(verdictOf(after, db) == Verdict::Changed, std::string("2: only play history changed: ") + said(verdictOf(after, db)));
        const auto then = toFileClock(std::chrono::sys_days(std::chrono::year(2017) / 1 / 1));
        fs::last_write_time(db, then);
        check(verdictOf(after, db) == Verdict::Changed, "2: new content with a 2017 time: changed");
        std::cout << "case 2 (a play, also stamped 2017: changed) OK\n";
    }

    // 3. Seabass's own reading leaves it the same, time and all: a
    //    read-only open and query, and the checked copy every page reads
    //    through (StickDatabaseRead). A remount is only simulated: the file
    //    is fingerprinted again by a fresh look, no real stick was used.
    {
        const fs::path db = engineCopy(fixture, scratch, "three");
        const UndoFingerprint after = undoFingerprintOf(db);
        const auto timeBefore = fs::last_write_time(db);
        check(!queryOne(db, "SELECT count(*) FROM Track;").empty(), "3: a read-only query");
        {
            const StickDatabaseRead read = StickDatabaseRead::engine(pathToUtf8(db.parent_path().parent_path()));
            (void)read;
        }
        check(fs::last_write_time(db) == timeBefore, "3: the time did not move");
        check(verdictOf(after, db) == Verdict::Same, std::string("3: read by Seabass: ") + said(verdictOf(after, db)));
        check(!besideAny(db), "3: nothing left beside it");
        std::cout << "case 3 (Seabass's own reading: the same) OK\n";
    }

    // 4. The time alone: whole quarter hours (time zone, summer time) are a
    //    shift, also of the time as FAT rounds it to its two seconds;
    //    anything else cannot be told.
    {
        const fs::path db = engineCopy(fixture, scratch, "four");
        // Not a whole second, as the copy may have it from the fixture.
        const auto now = fs::file_time_type::clock::now().time_since_epoch();
        fs::last_write_time(db, fs::file_time_type(now - now % std::chrono::seconds(2) + std::chrono::milliseconds(700)));
        const UndoFingerprint after = undoFingerprintOf(db);
        const auto at = fs::last_write_time(db);
        using namespace std::chrono;
        const auto rounded = fs::file_time_type(floor<duration<long long, std::ratio<2>>>(at.time_since_epoch()));
        for (const auto &[shift, want, what] : std::initializer_list<std::tuple<seconds, Verdict, const char *>>{
                 {hours(1), Verdict::Same, "an hour"},
                 {-hours(2), Verdict::Same, "two hours back"},
                 {minutes(30) + seconds(2), Verdict::CannotTell, "half an hour and two seconds"},
                 {seconds(2), Verdict::CannotTell, "two seconds"},
                 {minutes(7), Verdict::CannotTell, "seven minutes"},
                 {hours(1) + seconds(10), Verdict::CannotTell, "an hour and ten seconds"}}) {
            fs::last_write_time(db, at + shift);
            check(verdictOf(after, db) == want, std::string("4: ") + what + ": " + said(verdictOf(after, db)));
        }
        // Up a step only where this disk kept the 0.7 s: on FAT or exFAT the
        // save's own time is a whole step, so one a step on is another write.
        std::vector<seconds> shifts{seconds(0), seconds(minutes(30))};
        if (at != rounded) {
            shifts.insert(shifts.end(), {seconds(2), seconds(minutes(30)) + seconds(2)});
        } else {
            std::cout << "  case 4: NOT CHECKED here: rounded up to FAT's step, as this disk keeps no finer times itself\n";
        }
        for (const seconds shift : shifts) {
            fs::last_write_time(db, rounded + shift);
            check(verdictOf(after, db) == Verdict::Same,
                  "4: rounded to FAT's two seconds, " + std::to_string(shift.count()) + " s on: " + said(verdictOf(after, db)));
        }
        std::cout << "case 4 (the time rule) OK\n";
    }

    // 5. The gap the first page leaves: an older copy put back and one
    //    commit on top give the same change counter, size and first page as
    //    the save left. The time is what tells: refused, never "the same".
    {
        const fs::path db = engineCopy(fixture, scratch, "five");
        fs::path older = db;
        older += ".older";
        fs::copy_file(db, older);
        check(exec(db, "UPDATE Track SET comment = 'the save' WHERE id = (SELECT min(id) FROM Track);"), "5: the save's commit");
        const UndoFingerprint after = undoFingerprintOf(db);
        std::this_thread::sleep_for(std::chrono::milliseconds(3100));
        fs::copy_file(older, db, fs::copy_options::overwrite_existing);
        check(exec(db, "UPDATE Track SET comment = 'another program' WHERE id = (SELECT max(id) FROM Track);"),
              "5: another program's commit on the older copy");
        const UndoFingerprint now = undoFingerprintOf(db);
        check(now.size == after.size && now.content == after.content,
              "5: counter, size and first page match what the save left (the gap is real)");
        check(compareUndoFingerprintWithFile(after, db) != Verdict::Same,
              std::string("5: refused all the same: ") + said(compareUndoFingerprintWithFile(after, db)));
        // The same with the times a stick with steps of two seconds gives
        // them, on any disk (#491): two steps are two writes, however near.
        using Time = fs::file_time_type;
        using namespace std::chrono_literals;
        const Time step = Time(now.modified.time_since_epoch() - now.modified.time_since_epoch() % 2s);
        const auto at = [&](Time then, Time today) {
            UndoFingerprint saved = after;
            saved.modified = then;
            infrastructure::fileTimeHooksForTesting().time = [&](const fs::path &, Time) { return today; };
            const Verdict verdict = compareUndoFingerprintWithFile(saved, db);
            infrastructure::fileTimeHooksForTesting() = {};
            return verdict;
        };
        check(at(step, step + 2s) == Verdict::CannotTell, "5: one step later: refused");
        check(at(step + 2s, step) == Verdict::CannotTell, "5: one step earlier: refused");
        check(at(step, step + 1h + 2s) == Verdict::CannotTell, "5: an hour and one step: refused");
        check(at(step, step - 15min - 2s) == Verdict::CannotTell, "5: a quarter and one step: refused");
        check(at(step + 1s, step + 2s) == Verdict::CannotTell, "5: steps of one second, one later: refused");
        check(at(step + 20ms, step + 30ms) == Verdict::CannotTell, "5: steps of 10 ms, one later: refused");
        check(at(step + 300us, step + 700us) == Verdict::CannotTell, "5: two exact times: refused");
        check(at(step, step + 1h) == Verdict::Same, "5: an hour, by a zone: the same");
        // Exact when it was saved, and as the stick keeps it later.
        for (const auto exact : {step + 700ms, step + 1300ms + 7us}) {
            check(at(exact, step) == Verdict::Same, "5: rounded down later (Linux): the same");
            check(at(exact, step + 2s) == Verdict::Same, "5: rounded up later (Windows): the same");
            check(at(exact, step + 1h + 2s) == Verdict::Same, "5: rounded up, and an hour by a zone: the same");
            check(at(exact, step + 4s) == Verdict::CannotTell, "5: further than its step: refused");
        }
        check(at(step + 1234us, step + 10ms) == Verdict::Same, "5: rounded to 10 ms later (exFAT): the same");
        std::cout << "case 5 (older copy put back and one commit: refused) OK\n";
    }

    // 6. A -wal beside it with content: changed. An empty one: the same.
    {
        const fs::path db = engineCopy(fixture, scratch, "six");
        const UndoFingerprint after = undoFingerprintOf(db);
        fs::path wal = db;
        wal += "-wal";
        write(wal, "");
        check(verdictOf(after, db) == Verdict::Same, "6: an empty -wal: the same");
        write(wal, "frames");
        check(verdictOf(after, db) == Verdict::Changed, "6: a -wal with content: changed");
        // The -wal itself, as a file a save backed up: absent then, empty
        // now (a reader made it) is the same; with content, changed.
        fs::remove(wal);
        const UndoFingerprint walAfter = undoFingerprintOf(wal);
        write(wal, "");
        check(verdictOf(walAfter, wal) == Verdict::Same, "6: a -wal a reader left empty: the same");
        write(wal, "frames");
        check(verdictOf(walAfter, wal) == Verdict::Changed, "6: that -wal with content: changed");
        std::cout << "case 6 (-wal) OK\n";
    }

    // 7. A database in WAL mode is read whole, and asking its mode leaves
    //    no -shm.
    {
        const fs::path dir = scratch / "seven";
        fs::remove_all(dir);
        fs::create_directories(dir);
        const fs::path db = dir / "wal.db";
        check(exec(db, "PRAGMA journal_mode = WAL; CREATE TABLE t(x); INSERT INTO t VALUES (1);"), "7: a WAL database");
        check(queryOne(db, "PRAGMA journal_mode;") == "wal", "7: SQLite says WAL");
        for (const char *end : {"-wal", "-shm"}) {
            fs::path p = db;
            p += end;
            fs::remove(p);
        }
        const UndoFingerprint print = undoFingerprintOf(db);
        check(print.readable && print.kind == UndoFingerprintKind::Whole, "7: read whole");
        check(!besideAny(db), "7: asking left no -wal or -shm");
        std::cout << "case 7 (a WAL database is read whole) OK\n";
    }

    // 8. OneLibrary's exportLibrary.db is encrypted: its mode cannot be
    //    asked without the key, so it is read whole.
    {
        const fs::path dir = scratch / "eight";
        fs::remove_all(dir);
        fs::create_directories(dir);
        const fs::path db = dir / "exportLibrary.db";
        fs::copy_file(fixture / "rekordbox" / "rekordbox" / "exportLibrary.db", db);
        const UndoFingerprint print = undoFingerprintOf(db);
        check(print.readable && print.kind == UndoFingerprintKind::Whole, "8: exportLibrary.db is read whole");
        check(!besideAny(db), "8: nothing left beside it");
        std::cout << "case 8 (exportLibrary.db read whole) OK\n";
    }

    // 9. A file that cannot be read; one absent before and after; one that
    //    appeared.
    {
        const fs::path dir = scratch / "nine";
        fs::remove_all(dir);
        fs::create_directories(dir);
        const fs::path file = dir / "export.pdb";
        write(file, "rows");
        const UndoFingerprint after = undoFingerprintOf(file);
        fileIsUnreadableForTesting() = [p = pathToUtf8(file)](const std::string &path) { return path == p; };
        check(verdictOf(after, file) == Verdict::Unreadable, "9: unreadable");
        fileIsUnreadableForTesting() = nullptr;
        const fs::path absent = dir / "made";
        const UndoFingerprint none = undoFingerprintOf(absent);
        check(verdictOf(none, absent) == Verdict::Same, "9: absent before and after: the same");
        write(absent, "x");
        check(verdictOf(none, absent) == Verdict::Changed, "9: appeared: changed");
        std::cout << "case 9 (unreadable, absent, appeared) OK\n";
    }

    // 13. A file the system will not answer for (a link to itself: ELOOP,
    //     not "not found") is unreadable, not absent, and so is a -wal
    //     beside a database that will not answer.
    if (seabass::testing::diskHoldsNoLinks(scratch)) {
        std::cout << "case 13 (a file that does not answer) NOT CHECKED here: this disk holds no links\n";
    } else {
        const fs::path dir = scratch / "thirteen";
        fs::remove_all(dir);
        fs::create_directories(dir);
        const fs::path file = dir / "export.pdb";
        write(file, "rows");
        const UndoFingerprint after = undoFingerprintOf(file);
        fs::remove(file);
        fs::create_symlink(file.filename(), file);
        const UndoFingerprint looped = undoFingerprintOf(file);
        check(!looped.readable, "13: a file that does not answer is not readable");
        check(verdictOf(after, file) == Verdict::Unreadable, "13: unreadable, not changed");
        fs::remove(file);
        write(file, "rows");
        fs::path wal = file;
        wal += "-wal";
        fs::create_symlink(wal.filename(), wal);
        check(verdictOf(after, file) == Verdict::Unreadable, "13: a -wal that does not answer: unreadable");
        fs::remove(wal);
        fs::create_directory(wal);
        check(verdictOf(after, file) == Verdict::Unreadable, "13: a folder where the -wal goes is not an empty log");
        std::cout << "case 13 (a file that does not answer: unreadable) OK\n";
    }

    // 14. A path past 260 characters, and its -wal: the same on both sides
    //     (on Windows through longPathSafe(), inside the fingerprint).
    {
        // Set up and cleared through longPathSafe() (on Windows the plain
        // path fails past MAX_PATH before the fingerprint is reached); the
        // fingerprint gets the plain path, as Seabass names files.
        const fs::path top = fs::absolute(scratch) / "fourteen";
        // Not remove_all(): `top` is short, so longPathSafe() leaves it as it
        // is, and on Windows remove_all() then stops at the long names below.
        seabass::infrastructure::removeTreeBestEffort(top);
        fs::path dir = top;
        while (pathToUtf8(dir).size() < 280) {
            dir /= std::string(40, 'd');
        }
        fs::create_directories(seabass::infrastructure::longPathSafe(dir));
        const fs::path file = dir / "m.db";
        check(pathToUtf8(file).size() > 260, "14: the path is past 260 characters");
        write(seabass::infrastructure::longPathSafe(file), "not a database, read whole");
        const UndoFingerprint after = undoFingerprintOf(file);
        check(after.readable && after.present, "14: a long path is read");
        check(verdictOf(after, file) == Verdict::Same, "14: the same");
        fs::path wal = file;
        wal += "-wal";
        write(seabass::infrastructure::longPathSafe(wal), "frames");
        check(verdictOf(after, file) == Verdict::Changed, "14: its -wal is seen");
        seabass::infrastructure::removeTreeBestEffort(top);
        std::cout << "case 14 (a long path) OK\n";
    }

    // 11. A song from what the save wrote: nothing read then; at the press
    //     its first and last MB, and the whole file only when its time
    //     moved or is one a stick rounded. One the save only moved has no whole hash: a moved time
    //     cannot be told then.
    {
        const fs::path dir = scratch / "eleven";
        fs::remove_all(dir);
        fs::create_directories(dir);
        const fs::path song = dir / "song.mp3";
        std::string bytes(3u << 20, 'm');
        bytes[0] = 'I';
        write(song, bytes);
        hashing::Sha256 sha;
        sha.update(bytes);
        const std::string whole = hashing::toHex(sha.finish());
        // Long past, and finer than a stick keeps it, wherever the test runs.
        const auto longAgo = std::chrono::floor<std::chrono::duration<long long, std::ratio<2>>>(
            fs::last_write_time(song).time_since_epoch() - std::chrono::hours(48));
        fs::file_time_type says(longAgo + std::chrono::milliseconds(5));
        infrastructure::fileTimeHooksForTesting().time = [&says](const fs::path &, fs::file_time_type) { return says; };
        const auto at = says;
        const std::uint64_t before = undoFingerprintBytesRead();
        const UndoFingerprint after = undoFingerprintOfWritten(song, bytes.size(), at, whole, undoEndsHashOf(bytes));
        check(after.kind == UndoFingerprintKind::Ends && undoFingerprintBytesRead() == before,
              "11: by its ends, nothing read at the end of the save");
        check(verdictOf(after, song) == Verdict::Same, "11: untouched: the same");
        check(undoFingerprintBytesRead() - before == 2 * UndoEndsBytes, "11: the press read its two ends only");
        // Two writes a stick gives one time, days ago: read whole.
        {
            says = fs::file_time_type(longAgo);
            const UndoFingerprint first = undoFingerprintOfWritten(song, bytes.size(), says, whole, undoEndsHashOf(bytes));
            check(verdictOf(first, song) == Verdict::Same, "11: a rounded time, untouched: the same");
            std::string other = bytes;
            other[other.size() / 2] = 'X';
            write(song, other);
            check(verdictOf(first, song) == Verdict::Changed, "11: the middle rewritten in the same step: changed");
            // Compared with several in a row: read whole once.
            std::optional<std::string> read;
            const std::uint64_t readBefore = undoFingerprintBytesRead();
            for (int i = 0; i < 3; ++i) {
                check(compareUndoFingerprintWithFile(first, song, &read) == Verdict::Changed, "11: changed each time");
            }
            check(undoFingerprintBytesRead() - readBefore == 3 * 2 * UndoEndsBytes + other.size(),
                  "11: compared three times, read whole once");
            UndoFingerprint unhashed = first;
            unhashed.whole.clear();
            check(verdictOf(unhashed, song) == Verdict::Same, "11: only moved by the save, in the same step: not told");
            write(song, bytes);
        }
        // Only the time moved: read whole, the same.
        says = at + std::chrono::hours(1);
        check(verdictOf(after, song) == Verdict::Same, "11: only the time moved: read whole, the same");
        // The middle rewritten, the time moved: read whole, changed.
        bytes[bytes.size() / 2] = 'X';
        write(song, bytes);
        check(verdictOf(after, song) == Verdict::Changed, "11: the middle rewritten, the time moved: changed");
        // Moved by the save, no whole hash: a moved time cannot be told.
        UndoFingerprint moved = undoFingerprintOf(song);
        moved.modified -= std::chrono::minutes(7);
        check(moved.whole.empty() && verdictOf(moved, song) == Verdict::CannotTell,
              "11: a moved song with another time: cannot tell");
        infrastructure::fileTimeHooksForTesting() = {};
        std::cout << "case 11 (a song by its ends) OK\n";
    }

    // 12. Written, not read back: what Seabass wrote is what is compared;
    //     a file nothing vouches for cannot be told.
    {
        const fs::path dir = scratch / "twelve";
        fs::remove_all(dir);
        fs::create_directories(dir);
        const fs::path dat = dir / "ANLZ0000.DAT";
        write(dat, "PMAI grid");
        hashing::Sha256 sha;
        sha.update(std::string_view("PMAI grid"));
        const UndoFingerprint after = undoFingerprintOfWritten(dat, 9, fs::last_write_time(dat), hashing::toHex(sha.finish()), {});
        check(verdictOf(after, dat) == Verdict::Same, "12: as written: the same");
        write(dat, "PMAI cues");
        check(verdictOf(after, dat) == Verdict::Changed, "12: rewritten at the same size: changed");
        check(verdictOf(undoFingerprintUnknown(), dat) == Verdict::CannotTell, "12: nothing vouches for it: cannot tell");
        check(undoReadsBack(dir / "m.db") && undoReadsBack(dir / "exportLibrary.db") && !undoReadsBack(dat),
              "12: databases are read back, analysis files are not");
        std::cout << "case 12 (written, not read back) OK\n";
    }

    // 13. When a file's time may hide another write (#492).
    {
        using Time = fs::file_time_type;
        using namespace std::chrono_literals;
        const Time now = Time::clock::now();
        const Time second = Time(now.time_since_epoch() - now.time_since_epoch() % 2s);
        const auto hides = [&](Time modified, Time clock) {
            infrastructure::fileTimeHooksForTesting().clock = [clock] { return clock; };
            const bool may = infrastructure::timeMayHideAWrite(modified);
            infrastructure::fileTimeHooksForTesting() = {};
            return may;
        };
        check(hides(second, second) && hides(second, second + 1900ms), "13: a whole second, in its step");
        check(hides(second, second - 1900ms), "13: up to 2 s ahead of the clock, as Windows rounds");
        check(hides(second, second - 1h), "13: an hour ahead of the clock, by a zone");
        check(hides(second + 5ms, second - 1h), "13: an exact time ahead of the clock");
        check(!hides(second, second + 4s) && !hides(second, second + 1h), "13: a whole second long past");
        check(!hides(second + 5ms, second + 10ms), "13: an exact time just past");
        std::cout << "case 13 (when a time may hide a write) OK\n";
    }

    // 10. What it costs at the end of a save, on this computer's disk
    //     (a USB stick is slower; the save writes to its log what it took
    //     there): printed, not checked.
    {
        const fs::path dir = scratch / "ten";
        fs::remove_all(dir);
        fs::create_directories(dir);
        for (const fs::path &from : {fixture / "engine" / "Database2" / "m.db",
                                     fixture / "rekordbox" / "rekordbox" / "exportLibrary.db",
                                     fixture / "rekordbox" / "rekordbox" / "export.pdb"}) {
            const fs::path file = dir / from.filename();
            fs::copy_file(from, file);
            const auto start = std::chrono::steady_clock::now();
            const UndoFingerprint print = undoFingerprintOf(file);
            const auto took = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);
            std::cout << "  " << pathToUtf8(from.filename()) << ": " << fs::file_size(file) << " bytes, "
                      << (print.kind == UndoFingerprintKind::FirstPage ? "first page" : "whole") << ", " << took.count() << " us\n";
        }
        std::cout << "case 10 (cost printed) OK\n";
    }

    if (failures > 0) {
        std::cerr << "undo_fingerprint_test: " << failures << " FAILED\n";
        return 1;
    }
    std::cout << "undo_fingerprint_test: all passed\n";
    return 0;
}
