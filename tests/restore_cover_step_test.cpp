// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The last step of a restore onto a stick of another name (#518): the
// covers of the Engine library are prepared in the database the restore
// put in place. Another program that wrote that library in the meantime
// keeps what it wrote, with its time, and nothing notes it as the
// backup's. What the restore's own opening of the database does (a
// -journal rolled back, a -wal taken in) is no other program.

#include <sqlite3.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#if !defined(_WIN32)
#include <sys/wait.h>
#endif

#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "application/use_cases/vacuum_stick_backup.hpp"
#include "domain/product_names.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/engine/engine_artwork.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/restored_databases.hpp"
#include "infrastructure/stick_backup/sqlite_db_set.hpp"
#include "folder_link.hpp"
#include "scratch_path.hpp"
#include "stick_fixture.hpp"

using namespace seabass::application;
using namespace seabass::test_fixture;
namespace fs = std::filesystem;
namespace engine = seabass::infrastructure::engine;
namespace stick_backup = seabass::infrastructure::stick_backup;
using seabass::pathToUtf8;

namespace
{

int failures = 0;

void expect(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << "\n";
    failures += ok ? 0 : 1;
}

void require(bool ok, const std::string &what)
{
    if (!ok) {
        throw std::runtime_error("cannot test: " + what);
    }
}

const std::string Database = "Engine Library/Database2/m.db";

fs::path logOf(const fs::path &main, const char *suffix)
{
    return fs::path(main).concat(suffix);
}

sqlite3 *open(const fs::path &main)
{
    sqlite3 *db = nullptr;
    require(sqlite3_open(pathToUtf8(main).c_str(), &db) == SQLITE_OK, "open " + pathToUtf8(main));
    return db;
}

void run(sqlite3 *db, const std::string &sql)
{
    require(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK, sql + ": " + sqlite3_errmsg(db));
}

int writeOnce(const std::string &main)
{
    sqlite3 *db = nullptr;
    int answer = sqlite3_open(main.c_str(), &db);
    if (answer == SQLITE_OK) {
        answer = sqlite3_exec(db, "CREATE TABLE theirs(x);", nullptr, nullptr, nullptr);
    }
    sqlite3_close(db);
    return answer;
}

// The database and its logs, byte for byte.
std::map<std::string, std::string> setOn(const fs::path &main)
{
    std::map<std::string, std::string> set;
    for (const char *suffix : {"", "-wal", "-journal"}) {
        if (fs::exists(logOf(main, suffix))) {
            set[suffix] = readFile(logOf(main, suffix));
        }
    }
    return set;
}

// Which logs the library on the backed-up stick has.
enum class Logs { None, Wal, Journal, Both };

struct Case
{
    fs::path root;
    fs::path stick;
    fs::path target;
    fs::path main;  // the target's
    std::vector<std::int64_t> tracks;
    BackupStickOptions backup;
    bool isCopy = false;  // as Clone Stick writes it

    explicit Case(const std::string &name, Logs logs = Logs::None, bool coverLinks = true)
        : root(seabass::testing::scratchRoot() / ("seabass_restore_cover_step_test_" + name)), stick(root / "stick"),
          target(root / "target"), main(target / Database)
    {
        fs::remove_all(root);
        writeFile(stick / "Contents" / "a.mp3", pseudoRandom(9'000, 1), 1'700'000'000);
        createEngineDb(stick / Database);
        tracks = plantPlayerCoverLinks(stick, "STICK", coverLinks ? 3 : 0, coverLinks ? 2 : 0);
        giveLogs(logs);
        fs::last_write_time(stick / Database, stick_backup::fromUnixSeconds(1'700'000'300));
        fs::create_directories(target);
        backup.stickRoot = stick;
        backup.archivePath = root / "Seabass Backups" / "STICK.zip";
        backup.stickIdentifier = "uuid";
        backup.stickLabel = "STICK";
        require(BackupStick::execute(backup).status == BackupOutcomeStatus::Complete, "a complete backup");
    }
    ~Case()
    {
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    // A real -wal with a commit in it, a real -journal of a commit that
    // stopped half way: the database is copied away while it is written.
    void giveLogs(Logs logs)
    {
        if (logs == Logs::None) {
            return;
        }
        const fs::path db = stick / Database;
        const fs::path aside = root / "aside";
        fs::create_directories(aside);
        sqlite3 *writer = open(db);
        const char *suffix = "-wal";
        if (logs == Logs::Journal) {
            suffix = "-journal";
            run(writer, "CREATE TABLE filler(x); WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 400) "
                        "INSERT INTO filler SELECT randomblob(900) FROM n;");
            run(writer, "PRAGMA synchronous=FULL; PRAGMA cache_size=1; BEGIN IMMEDIATE; UPDATE filler SET x = randomblob(900);");
        } else {
            run(writer, "PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0; CREATE TABLE inTheLog(x); "
                        "INSERT INTO inTheLog VALUES (1);");
        }
        fs::copy_file(db, aside / "m.db");
        fs::copy_file(logOf(db, suffix), aside / "log");
        sqlite3_close(writer);
        require(fs::file_size(aside / "log") > 512, "a log with something in it");
        for (const char *old : {"-wal", "-shm", "-journal"}) {
            fs::remove(logOf(db, old));
        }
        fs::rename(aside / "m.db", db);
        fs::rename(aside / "log", logOf(db, suffix));
        if (logs == Logs::Both) {
            writeFile(logOf(db, "-journal"), pseudoRandom(700, 9), 1'700'000'300);
        }
        fs::remove_all(aside);
    }

    RestoreSummary restore(const std::string &label)
    {
        RestoreOptions options;
        options.archivePath = backup.archivePath;
        options.targetRoot = target;
        options.targetLabel = label;
        options.isCopy = isCopy;
        const RestoreSummary summary = RestoreStickBackup::execute(options);
        require(summary.writeErrors.empty(),
                "a restore without write errors" + (summary.writeErrors.empty() ? "" : ": " + summary.writeErrors.front()));
        return summary;
    }
};

// Another program at the library: one more table, one more row. With
// `inTheLog` its change stays in the -wal while it goes on using the
// library, until close().
struct Other
{
    sqlite3 *db = nullptr;
    std::map<std::string, std::string> left;  // the set as it wrote it
    fs::file_time_type time;

    void write(const fs::path &main, bool inTheLog = false, const std::string &more = {})
    {
        db = open(main);
        run(db, inTheLog ? "PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0;" : "PRAGMA journal_mode=DELETE;");
        run(db, "CREATE TABLE IF NOT EXISTS theirs(x); INSERT INTO theirs VALUES (1);" + more);
        if (!inTheLog) {
            close();
        }
        setTimeOf(main);
        left = setOn(main);
    }
    // A time of its own: later than the backup's.
    void setTimeOf(const fs::path &main)
    {
        time = stick_backup::fromUnixSeconds(1'750'000'000);
        fs::last_write_time(main, time);
    }
    void close()
    {
        sqlite3_close(db);
        db = nullptr;
    }
    // Stopped short: its -wal stays, and nobody has the library open.
    void stop()
    {
        sqlite3_db_config(db, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, nullptr);
        close();
    }
    ~Other() { close(); }
};

struct Hooks
{
    ~Hooks()
    {
        restoreCoverStepHookForTesting = nullptr;
        restoreDatabaseStepHookForTesting = nullptr;
        engine::coverLinksHookForTesting = nullptr;
    }
    static void at(CoverStep wanted, const std::function<void(const fs::path &)> &act)
    {
        restoreCoverStepHookForTesting = [wanted, act](const fs::path &main, CoverStep now) {
            if (now == wanted) {
                act(main);
            }
        };
    }
};

std::string self;

// Another program's try to write the library, answered with SQLite's own
// code. A process of its own: POSIX locks do not hold off the one that has
// them.
int writeAsAnotherProcess(const fs::path &main)
{
#if defined(_WIN32)
    return writeOnce(pathToUtf8(main));
#else
    const int status = std::system(("'" + self + "' --write '" + pathToUtf8(main) + "'").c_str());
    require(status != -1 && WIFEXITED(status) && WEXITSTATUS(status) < 126, "the other process ran");
    return WEXITSTATUS(status);
#endif
}

constexpr const char *NotReadAgain =
    "Some covers may not show on players. The Engine DJ library could not be read again after it was restored, so "
    "Seabass did not prepare its covers. Close other programs that use the stick, then restore again. If this happens "
    "again, the stick may be failing.";
constexpr const char *InUse =
    "Some covers may not show on players. Another program is using the Engine DJ library, so Seabass could not prepare "
    "its covers. Close that program, then restore again.";
constexpr const char *Warning =
    "Some covers may not show on players. The Engine DJ library was written after it was restored, by another program "
    "perhaps, so Seabass left it as it is. Close other programs that use the stick, then restore again. That puts back "
    "the library from the backup; the changes the other program made are lost.";

int warnings(const RestoreSummary &summary, const std::string &text)
{
    return static_cast<int>(std::count_if(summary.warnings.begin(), summary.warnings.end(), [&](const std::string &w) {
        return w.find(text) != std::string::npos;
    }));
}

std::string allWarnings(const RestoreSummary &summary)
{
    std::string all;
    for (const std::string &w : summary.warnings) {
        all += " | " + w;
    }
    return all;
}

// The same three of a clone, which has no backup to restore.
constexpr const char *CopyNotReadAgain =
    "Some covers may not show on players. The Engine DJ library could not be read again after it was copied, so Seabass "
    "did not prepare its covers. Close other programs that use the stick, then clone again. If this happens again, the "
    "stick may be failing.";
constexpr const char *CopyInUse =
    "Some covers may not show on players. Another program is using the Engine DJ library, so Seabass could not prepare "
    "its covers. Close that program, then clone again.";
constexpr const char *CopyWarning =
    "Some covers may not show on players. The Engine DJ library was written after it was copied, by another program "
    "perhaps, so Seabass left it as it is. Close other programs that use the stick, then clone again. That puts back the "
    "library from the source stick; the changes the other program made are lost.";

void aCloneSaysItOfACopy()
{
    const auto said = [](const std::string &what, const char *text, const std::function<void(const fs::path &)> &act) {
        Case c("copy_" + what);
        c.isCopy = true;
        Hooks hooks;
        Hooks::at(CoverStep::Before, act);
        const RestoreSummary summary = c.restore("C");
        expect(warnings(summary, text) == 1 && summary.warnings.size() == 1, "a clone, " + what + ":" + allWarnings(summary));
    };
    {
        Other other;
        said("written", CopyWarning, [&](const fs::path &main) { other.write(main); });
    }
    {
        Other other;
        said("in_use", CopyInUse, [&](const fs::path &main) {
            other.db = open(main);
            run(other.db, "BEGIN IMMEDIATE;");
        });
        other.close();
    }
#if !defined(_WIN32)
    said("not_read", CopyNotReadAgain, [](const fs::path &main) {
        const fs::path link = logOf(main, "-journal");
        fs::create_symlink(link.filename(), link);
    });
#endif
}

// Nothing on the stick or in the result calls the library, as it is now,
// what this restore made.
void expectNotNotedAsOurs(const Case &c, const RestoreSummary &summary, const std::string &label, const std::string &what)
{
    expect(stick_backup::vouchedRestoredDatabases(c.target, label).empty(), what + "no record calls it the backup's");
    expect(stick_backup::readRestoredDatabases(c.target).count(Database) == 0, what + "none is there that would");
    const auto now = stick_backup::fingerprintDbSet(c.main);
    for (const RestoreFileStamp &stamp : summary.libraryStamps) {
        if (stamp.database && stamp.relative == Database) {
            expect(!now || stamp.finishedFingerprint != now->toHex(), what + "the result does not call it the restore's work");
        }
    }
}

// `writtenWhileOpen`: the restore had the library open, and had written it,
// when the other program did. On FAT and exFAT Windows then dates it anew as
// the restore closes it, with nothing written.
void expectLeftAlone(const Case &c, const Other &other, const std::string &what, bool writtenWhileOpen = false)
{
    expect(setOn(c.main) == other.left, what + "the library is byte for byte what the other program wrote");
    if (writtenWhileOpen && seabass::testing::diskHoldsNoLinks(c.target)) {
        std::cout << what << "its time NOT CHECKED here: FAT and exFAT date it anew as it is closed\n";
        return;
    }
    expect(fs::last_write_time(c.main) == other.time, what + "and keeps its time");
}

void writtenBeforeTheCovers(bool inTheLog)
{
    const std::string what = std::string("written before the covers") + (inTheLog ? ", into a -wal: " : ": ");
    Case c(inTheLog ? "before_wal" : "before");
    Other other;
    Hooks hooks;
    Hooks::at(CoverStep::Before, [&](const fs::path &main) { other.write(main, inTheLog); });
    const RestoreSummary summary = c.restore("C");
    expectLeftAlone(c, other, what);
    expect(summary.coversCopied == 0 && summary.coverLinksRenamed == 0, what + "no cover is counted");
    expect(warnings(summary, Warning) == 1, what + "it is said, with the way out:" + allWarnings(summary));
    expectNotNotedAsOurs(c, summary, "C", what);
    other.close();
    restoreCoverStepHookForTesting = nullptr;
    // The way out does what it says.
    const RestoreSummary again = c.restore("C");
    expect(again.coversCopied == 2 && again.coverLinksRenamed == 1 && warnings(again, "covers") == 0,
           what + "restoring again prepares the covers:" + allWarnings(again));
}

void writtenIntoAnUnchangedLibrary()
{
    const std::string what = "an unchanged library, written before the covers: ";
    Case c("unchanged");
    c.restore("STICK");
    Other other;
    Hooks hooks;
    Hooks::at(CoverStep::Before, [&](const fs::path &main) { other.write(main); });
    const RestoreSummary summary = c.restore("C");
    require(summary.filesWritten == 0, "a library found unchanged");
    expectLeftAlone(c, other, what);
    expect(warnings(summary, Warning) == 1, what + "it is said:" + allWarnings(summary));
    expect(std::find(summary.librariesKept.begin(), summary.librariesKept.end(), seabass::domain::product_names::kEngineDjLibrary)
               == summary.librariesKept.end(),
           what + "it is not called the backup's, already there");
    expectNotNotedAsOurs(c, summary, "C", what);
}

void writtenIntoAnEarlierRestoresLibrary()
{
    const std::string what = "a library as an earlier restore left it, written before the covers: ";
    Case c("as_restored");
    c.restore("C");
    require(stick_backup::vouchedRestoredDatabases(c.target, "C").size() == 1, "a record of the first restore");
    const std::string record = readFile(c.target / std::string(stick_backup::RestoredDatabasesPath));
    {
        const RestoreSummary second = c.restore("C");
        require(second.filesWritten == 0, "a library found as the first restore left it");
        expect(readFile(c.target / std::string(stick_backup::RestoredDatabasesPath)) == record,
               "nobody writing: the record of an earlier restore stays as it was");
    }
    Other other;
    Hooks hooks;
    // With a link to the backup's stick, which this step would rename.
    Hooks::at(CoverStep::Before, [&](const fs::path &main) {
        other.write(main, false,
                    "UPDATE AlbumArt SET hash = CAST('image://fileart//media/STICK/PIONEER/Artwork/00001/cover2.jpg' AS BLOB) "
                    "WHERE CAST(hash AS TEXT) LIKE 'image://%';");
    });
    const RestoreSummary summary = c.restore("C");
    require(summary.filesWritten == 0, "a library found as an earlier restore left it");
    require(readFile(c.main).find("media/STICK/") != std::string::npos, "a link to the backup's stick");
    expectLeftAlone(c, other, what);
    expectNotNotedAsOurs(c, summary, "C", what);
}

void writtenAfterTheCoversOfAnEarlierRestore()
{
    const std::string what = "a library as an earlier restore left it, written after the covers: ";
    Case c("as_restored_after");
    c.restore("C");
    Other other;
    Hooks hooks;
    Hooks::at(CoverStep::After, [&](const fs::path &main) { other.write(main); });
    const RestoreSummary summary = c.restore("C");
    require(summary.filesWritten == 0, "a library found as an earlier restore left it");
    expectLeftAlone(c, other, what);
    expectNotNotedAsOurs(c, summary, "C", what);
}

// Another program's -wal, left there with nobody using the library: SQLite
// takes such a log in when the next one to open the library closes it.
void leftWithALogBeforeTheCovers()
{
    const std::string what = "another program's -wal, left there before the covers: ";
    Case c("before_left_wal");
    Other other;
    Hooks hooks;
    Hooks::at(CoverStep::Before, [&](const fs::path &main) {
        other.write(main, true);
        other.stop();
        // On FAT and exFAT Windows dated the library anew as its writer closed it.
        other.setTimeOf(main);
        require(setOn(main) == other.left, "a -wal left behind");
    });
    const RestoreSummary summary = c.restore("C");
    restoreCoverStepHookForTesting = nullptr;
    expectLeftAlone(c, other, what);
    expectNotNotedAsOurs(c, summary, "C", what);
}

// A backup without an Engine library, restored onto a stick with another name
// that has one: that library is the stick's own, and stays as it is.
void aLibraryTheBackupDoesNotHold()
{
    const std::string what = "an Engine library the backup does not hold: ";
    Case c("not_in_the_backup");
    fs::remove_all(c.stick / "Engine Library");
    fs::remove_all(c.backup.archivePath.parent_path());
    require(BackupStick::execute(c.backup).status == BackupOutcomeStatus::Complete, "a backup without an Engine library");
    createEngineDb(c.main);
    plantPlayerCoverLinks(c.target, "THEIRS", 3, 2);
    fs::last_write_time(c.main, stick_backup::fromUnixSeconds(1'700'000'900));
    const auto before = setOn(c.main);
    const auto timeBefore = fs::last_write_time(c.main);
    const RestoreSummary summary = c.restore("C");
    expect(summary.filesWritten > 0, what + "the backup is restored");
    expect(setOn(c.main) == before && fs::last_write_time(c.main) == timeBefore, what + "not a byte of it changes");
    expect(summary.coversCopied == 0 && summary.coverLinksRenamed == 0 && warnings(summary, "covers") == 0,
           what + "and nothing is said of its covers");
}

// Another program once the library is known to be the restored one, and
// between the copied covers and the renamed links: it waits for all of it,
// or what this step writes goes on top of its change.
void nobodyDuringTheStep()
{
    Case c("during");
    std::map<engine::CoverLinksStep, int> answers;
    Hooks hooks;
    engine::coverLinksHookForTesting = [&](const std::string &databaseFile, engine::CoverLinksStep step) {
        if (step != engine::CoverLinksStep::Committed) {
            require(answers.count(step) == 0, "each step once");
            answers[step] = writeAsAnotherProcess(seabass::pathFromUtf8(databaseFile));
        }
    };
    const RestoreSummary summary = c.restore("C");
    require(answers.size() == 2, "both steps");
    for (const auto &[step, answer] : answers) {
        expect(answer == SQLITE_BUSY,
               std::string(step == engine::CoverLinksStep::Checked ? "once the library is checked"
                                                                   : "between the copied covers and the renamed links")
                   + ": it cannot be written by another program (" + std::to_string(answer) + ")");
    }
    expect(summary.coversCopied == 2 && summary.coverLinksRenamed == 1, "nobody during the step: both are done");
}

// Another program's commit right after this step's, before what it left is
// read.
void writtenRightAfterTheCommit()
{
    const std::string what = "written right after the commit: ";
    Case c("committed");
    Other other;
    Hooks hooks;
    engine::coverLinksHookForTesting = [&](const std::string &databaseFile, engine::CoverLinksStep step) {
        if (step == engine::CoverLinksStep::Committed) {
            other.write(seabass::pathFromUtf8(databaseFile));
        }
    };
    const RestoreSummary summary = c.restore("C");
    expectLeftAlone(c, other, what, true);
    expect(summary.coversCopied == 2 && summary.coverLinksRenamed == 1, what + "the covers are there");
    expectNotNotedAsOurs(c, summary, "C", what);
}

void writtenAfterTheCovers(bool inTheLog)
{
    const std::string what = std::string("written right after the covers") + (inTheLog ? ", into a -wal: " : ": ");
    Case c(inTheLog ? "after_wal" : "after");
    Other other;
    Hooks hooks;
    Hooks::at(CoverStep::After, [&](const fs::path &main) { other.write(main, inTheLog); });
    const RestoreSummary summary = c.restore("C");
    expectLeftAlone(c, other, what);
    expect(summary.coversCopied == 2 && summary.coverLinksRenamed == 1 && warnings(summary, "covers") == 0,
           what + "the covers are there, so nothing is said of them:" + allWarnings(summary));
    expectNotNotedAsOurs(c, summary, "C", what);
}

// The backup's own stick: no cover is touched, and the record is written
// all the same.
void writtenWithNoCoversToPrepare()
{
    const std::string what = "no covers to prepare: ";
    Case c("same_name");
    Other other;
    Hooks hooks;
    Hooks::at(CoverStep::Before, [&](const fs::path &main) { other.write(main); });
    const RestoreSummary summary = c.restore("STICK");
    expectLeftAlone(c, other, what);
    expect(warnings(summary, "covers") == 0, what + "nothing is said of covers:" + allWarnings(summary));
    expectNotNotedAsOurs(c, summary, "STICK", what);
}

// Nobody else writing: the covers are prepared and noted, whichever log
// the library came with.
void nobodyElse(Logs logs, const std::string &name)
{
    const std::string what = "nobody else writing, a library with " + name + ": ";
    Case c("alone_" + std::to_string(static_cast<int>(logs)), logs);
    const RestoreSummary summary = c.restore("C");
    expect(summary.coversCopied == 2 && summary.coverLinksRenamed == 1,
           what + "the covers are written (" + std::to_string(summary.coversCopied) + ", " + std::to_string(summary.coverLinksRenamed) + ")");
    expect(warnings(summary, "cover") == 0, what + "no warning:" + allWarnings(summary));
    expect(stick_backup::toUnixSeconds(fs::last_write_time(c.main)) == 1'700'000'300, what + "the library has the backup's time");
    expect(stick_backup::vouchedRestoredDatabases(c.target, "C").size() == 1, what + "the record knows it as the backup's");
    const auto now = stick_backup::fingerprintDbSet(c.main);
    bool stamped = false;
    for (const RestoreFileStamp &stamp : summary.libraryStamps) {
        stamped = stamped || (stamp.relative == Database && now && stamp.finishedFingerprint == now->toHex());
    }
    expect(stamped, what + "and the result knows it as the restore's work");
    for (const std::string which : {"second", "third"}) {
        expect(c.restore("C").filesWritten == 0, what + "a " + which + " restore has nothing to write");
        expect(stick_backup::vouchedRestoredDatabases(c.target, "C").size() == 1, what + "and the record still knows it");
    }
    // Last: looking into a library that uses a -wal leaves an empty one there.
    expect(isStoredCoverFile(c.target, coverOf(c.target, c.tracks[0]))
               && coverOf(c.target, c.tracks[2]).hash == "image://fileart//media/C/PIONEER/Artwork/00001/cover2.jpg",
           what + "and are in the library");
}

// No cover to change, so nothing is written after the library went in, and
// it still is not the backup's by its fingerprint: one the backup keeps
// vacuumed never is, and looking into one that uses a -wal leaves an empty
// log. The record is what says that the stick holds the backup.
void nothingToChange(Logs logs, bool vacuumed, const std::string &label)
{
    const std::string what = std::string("no cover to change, ") + (vacuumed ? "a vacuumed backup" : "a library with a -wal")
        + ", onto " + label + ": ";
    Case c(std::string("no_change_") + (vacuumed ? "vacuumed_" : "wal_") + label, logs, false);
    if (vacuumed) {
        sqlite3 *db = open(c.stick / Database);
        run(db, "CREATE TABLE filler(x); WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 400) "
                "INSERT INTO filler SELECT randomblob(900) FROM n; DROP TABLE filler;");
        sqlite3_close(db);
        require(BackupStick::execute(c.backup).status == BackupOutcomeStatus::Complete, "a complete backup");
        VacuumStickBackupOptions options;
        options.archivePath = c.backup.archivePath;
        const VacuumOutcome outcome = VacuumStickBackup::execute(options);
        require(outcome.status == VacuumOutcome::Status::Vacuumed && outcome.databasesVacuumed == 1, "a vacuumed backup");
    }
    for (const std::string which : {"first", "second", "third"}) {
        const RestoreSummary summary = c.restore(label);
        require(summary.coversCopied == 0 && summary.coverLinksRenamed == 0, "no cover to change");
        expect(summary.warnings.empty(), what + "the " + which + " restore warns of nothing:" + allWarnings(summary));
        const auto record = stick_backup::vouchedRestoredDatabases(c.target, label);
        const auto described = RestoreStickBackup::describe(c.backup.archivePath);
        const auto live = stick_backup::fingerprintDbSet(c.main);
        require(live && described.databaseFingerprints.size() == 1, "one database in the backup");
        expect(stick_backup::holdsBackupDatabase(record, Database, described.databaseFingerprints[0].second, live->toHex(),
                                                 described.databaseContents.count(Database) != 0 ? described.databaseContents.at(Database) : ""),
               what + "after the " + which + " restore the stick holds the backup");
        // Onto its own stick a vacuumed database is written again, as ever.
        if (which != "first" && label != "STICK") {
            expect(summary.filesWritten == 0, what + "the " + which + " restore has nothing to write");
        }
    }
}

// Another program that has the library open and locked: said so, with what
// to do.
void lockedByAnotherProgram(const std::string &how, const std::string &begin)
{
    const std::string what = "locked by another program, " + how + ": ";
    Case c("locked_" + how);
    Other other;
    Hooks hooks;
    Hooks::at(CoverStep::Before, [&](const fs::path &main) {
        other.db = open(main);
        run(other.db, begin.c_str());
    });
    const RestoreSummary summary = c.restore("C");
    expect(warnings(summary, InUse) == 1 && summary.warnings.size() == 1, what + "it is said, with the way out:" + allWarnings(summary));
    expect(summary.coversCopied == 0 && summary.coverLinksRenamed == 0, what + "no cover is counted");
    other.close();
    restoreCoverStepHookForTesting = nullptr;
    expectNotNotedAsOurs(c, summary, "C", what);
    const RestoreSummary again = c.restore("C");
    expect(again.coversCopied == 2 && again.coverLinksRenamed == 1 && again.warnings.empty(),
           what + "restoring again prepares the covers:" + allWarnings(again));
}

#if !defined(_WIN32)
// The library cannot be read whole when the step looks at it: no word of
// another program that wrote it. A link to itself where a log would be
// makes the look fail.
void notReadAgain(Logs logs, bool asRestored)
{
    const std::string what = std::string("not read again") + (asRestored ? ", as an earlier restore left it: " : ": ");
    Case c("unread_" + std::to_string(static_cast<int>(logs)) + (asRestored ? "_as_restored" : ""), logs);
    if (asRestored) {
        c.restore("C");
    }
    fs::path link;
    Hooks hooks;
    Hooks::at(CoverStep::Before, [&](const fs::path &main) {
        link = logOf(main, logs == Logs::Journal ? "-wal" : "-journal");
        fs::create_symlink(link.filename(), link);
        require(!stick_backup::readDbSetContents(main), "a library that cannot be read whole");
    });
    const RestoreSummary summary = c.restore("C");
    fs::remove(link);
    restoreCoverStepHookForTesting = nullptr;
    expect(warnings(summary, NotReadAgain) == 1 && summary.warnings.size() == 1, what + "it is said as that:" + allWarnings(summary));
    expectNotNotedAsOurs(c, summary, "C", what);
    const RestoreSummary again = c.restore("C");
    expect(again.coversCopied == 2 && again.coverLinksRenamed == 1 && again.warnings.empty(),
           what + "restoring again prepares the covers:" + allWarnings(again));
}
#endif

// A stick's name no link can have: the covers are copied all the same, and
// only the link without an image is left.
void aNameNoLinkCanHave()
{
    Case c("slash");
    const RestoreSummary summary = c.restore("A/B");
    expect(summary.coversCopied == 2 && summary.coverLinksRenamed == 0 && summary.coverLinksLeft == 1,
           "a name with a slash: two covers copied, one left:" + allWarnings(summary));
    expect(warnings(summary, "1 covers could not be copied") == 1, "a name with a slash: the one left is said");
}

// A stick pulled at any step, of a library with two logs: until both are
// there, the next backup says that a restore did not finish.
void pulledBetweenTwoLogs()
{
    Case c("two_logs", Logs::Both);
    const std::map<std::string, std::string> whole = setOn(c.stick / Database);
    require(whole.size() == 3, "a library with two logs");
    int steps = 0;
    int without = 0;
    Hooks hooks;
    std::vector<fs::path> stopped;
    restoreDatabaseStepHookForTesting = [&](const fs::path &) {
        stopped.push_back(c.root / ("stopped" + std::to_string(++steps)));
        fs::copy(c.target, stopped.back(), fs::copy_options::recursive);
    };
    c.restore("STICK");
    restoreDatabaseStepHookForTesting = nullptr;
    for (std::size_t at = 0; at < stopped.size(); ++at) {
        const std::map<std::string, std::string> there = setOn(stopped[at] / Database);
        if (there.count("") == 0 || there == whole) {
            continue;
        }
        ++without;
        BackupStickOptions options = c.backup;
        options.stickRoot = stopped[at];
        options.archivePath = c.root / ("archive" + std::to_string(at)) / "STICK.zip";
        fs::create_directories(options.archivePath.parent_path());
        fs::copy_file(c.backup.archivePath, options.archivePath);
        expect(!BackupStick::execute(options).unfinishedRestore.empty(),
               "two logs, stopped at step " + std::to_string(at + 1) + " with " + std::to_string(there.size() - 1)
                   + " of them there: the next backup says the restore did not finish");
    }
    require(without >= 2, "stopped with no log and with one of two");
}

}  // namespace

#if !defined(_WIN32)
// A restore whose last flush fails notes nothing on the stick: the record
// would vouch for a library that perhaps did not arrive (#532). One that is
// there goes, and none is made until the stick was unplugged.
void aFlushThatFailsLeavesNoRecord()
{
    Case c("flush_fails");
    // The target is a stick here, and folders are made only on one: a
    // plain folder has to hold a library for that (paths::isStickRoot()).
    fs::create_directories(c.target / "PIONEER");
    const auto noted = [&c] { return stick_backup::readRestoredDatabases(c.target).count(Database) == 1; };
    const auto restore = [&c](std::optional<EarlierFailedFlush> earlier, bool fails) {
        RestoreOptions options;
        options.archivePath = c.backup.archivePath;
        options.targetRoot = c.target;
        options.targetLabel = "OTHER";
        options.targetIsStick = true;
        options.earlierFailedFlush = earlier;
        if (fails) {
            seabass::infrastructure::setFilesystemFlushForTests([](const std::string &, std::error_code &error) {
                error = std::error_code(EIO, std::generic_category());
                return seabass::infrastructure::FilesystemFlush::Failed;
            });
        }
        const RestoreSummary summary = RestoreStickBackup::execute(options);
        seabass::infrastructure::setFilesystemFlushForTests({});
        return summary;
    };
    expect(restore({}, true).flushFailed && !noted(), "the last flush fails: nothing is noted");
    require(fs::is_regular_file(c.target / Database), "the library was written all the same");
    restore(EarlierFailedFlush{}, false);
    expect(!noted(), "nor by the next restore, the stick not unplugged");
    expect(restore(EarlierFailedFlush{true, false}, false).status == RestoreSummary::Status::Restored && noted(),
           "unplugged since: noted");
    expect(restore({}, true).flushFailed && !noted(), "an earlier restore's record goes when it fails");
}
#endif

int main(int argc, char **argv)
{
    if (argc == 3 && std::string(argv[1]) == "--write") {
        return writeOnce(argv[2]) & 0xff;
    }
    self = argv[0];
    try {
        writtenBeforeTheCovers(false);
        writtenBeforeTheCovers(true);
        writtenIntoAnUnchangedLibrary();
        writtenIntoAnEarlierRestoresLibrary();
        writtenAfterTheCoversOfAnEarlierRestore();
        leftWithALogBeforeTheCovers();
        aLibraryTheBackupDoesNotHold();
        nobodyDuringTheStep();
        writtenRightAfterTheCommit();
        writtenAfterTheCovers(false);
        writtenAfterTheCovers(true);
        writtenWithNoCoversToPrepare();
        nobodyElse(Logs::None, "no log");
        nobodyElse(Logs::Wal, "a -wal");
        nobodyElse(Logs::Journal, "a -journal");
        nothingToChange(Logs::None, true, "STICK");
        nothingToChange(Logs::None, true, "C");
        nothingToChange(Logs::Wal, false, "C");
        lockedByAnotherProgram("for writing", "BEGIN IMMEDIATE;");
        lockedByAnotherProgram("whole", "BEGIN EXCLUSIVE;");
        // It only reads: the covers are begun, and stopped as they are committed.
        lockedByAnotherProgram("for reading", "BEGIN; SELECT * FROM AlbumArt;");
#if !defined(_WIN32)
        aFlushThatFailsLeavesNoRecord();
        notReadAgain(Logs::None, false);
        notReadAgain(Logs::Journal, false);
        notReadAgain(Logs::None, true);
#endif
        aNameNoLinkCanHave();
        aCloneSaysItOfACopy();
        pulledBetweenTwoLogs();
    } catch (const std::exception &e) {
        std::cerr << e.what() << "\n";
        return 1;
    }
    return failures == 0 ? 0 : 1;
}
