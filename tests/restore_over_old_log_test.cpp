// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Restoring a backup whose database has no -wal or -journal onto a stick
// that has one beside that database. SQLite plays a log it finds beside a
// database back into it, so an old one left there undoes the restore, or
// damages what was restored. Here the log is a real one, with frames or
// pages in it, and the restored database is opened afterwards: it has to be
// whole and hold what the backup holds. Plain SQLite stands for Engine's
// m.db, SQLCipher for Device Library Plus's exportLibrary.db. The same
// for a clone, for a backup that has a log of its own, for a restore
// stopped at any step, and for a log that cannot be moved out of the way.

// Before sqlite3.h, whose macros have the names of its constants.
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"

#include <sqlite3.h>

#include <cassert>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/clone_stick.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"
#include "stick_fixture.hpp"

using namespace seabass::application;
using namespace seabass::test_fixture;
namespace fs = std::filesystem;
namespace onelibrary = seabass::infrastructure::onelibrary;
using seabass::pathToUtf8;

namespace
{

int failures = 0;

void expect(bool ok, const std::string &what)
{
    if (!ok) {
        std::cout << "FAILED: " << what << "\n";
        ++failures;
    }
}

struct Database
{
    virtual ~Database() = default;
    virtual void exec(const std::string &sql) = 0;
    virtual std::vector<std::string> query(const std::string &sql) = 0;
};

struct Plain : Database
{
    sqlite3 *db = nullptr;
    explicit Plain(const fs::path &path)
    {
        if (sqlite3_open(pathToUtf8(path).c_str(), &db) != SQLITE_OK) {
            throw std::runtime_error("cannot open");
        }
    }
    ~Plain() override { sqlite3_close(db); }
    void exec(const std::string &sql) override
    {
        if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) {
            throw std::runtime_error(sqlite3_errmsg(db));
        }
    }
    std::vector<std::string> query(const std::string &sql) override
    {
        std::vector<std::string> rows;
        const auto add = [](void *out, int, char **values, char **) {
            static_cast<std::vector<std::string> *>(out)->push_back(values[0] != nullptr ? values[0] : "");
            return 0;
        };
        if (sqlite3_exec(db, sql.c_str(), add, &rows, nullptr) != SQLITE_OK) {
            throw std::runtime_error(sqlite3_errmsg(db));
        }
        return rows;
    }
};

struct Encrypted : Database
{
    onelibrary::SqlCipherLibrary lib;
    onelibrary::SqlCipherDb db;
    explicit Encrypted(const fs::path &path) : db(lib, pathToUtf8(path), /*readOnly=*/false)
    {
        db.exec("PRAGMA key = 'a key of this test';");
    }
    void exec(const std::string &sql) override { db.exec(sql); }
    std::vector<std::string> query(const std::string &sql) override
    {
        onelibrary::SqlCipherStatement statement(db, sql);
        std::vector<std::string> rows;
        while (statement.step()) {
            rows.push_back(statement.columnText(0));
        }
        return rows;
    }
};

struct Kind
{
    std::string name;
    fs::path relative;
    bool encrypted;
    std::unique_ptr<Database> open(const fs::path &path) const
    {
        if (encrypted) {
            return std::make_unique<Encrypted>(path);
        }
        return std::make_unique<Plain>(path);
    }
};

// `count` tracks called `<name> 1` and on, on enough pages that a log holds
// some of them and not others.
void fill(Database &db, const std::string &name, int count)
{
    db.exec("CREATE TABLE t(id INTEGER PRIMARY KEY, name TEXT, filler TEXT); CREATE INDEX t_name ON t(name);");
    db.exec("WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < " + std::to_string(count)
            + ") INSERT INTO t(name, filler) SELECT '" + name + " ' || i, hex(zeroblob(150)) FROM n;");
}

// What a program that opens the files at `path` reads: a line for what is
// wrong with it, else every track. Copied first, as opening changes them.
std::vector<std::string> contentOf(const Kind &kind, const fs::path &path, const fs::path &scratch)
{
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    for (const char *suffix : {"", "-wal", "-journal"}) {
        if (fs::exists(fs::path(path).concat(suffix))) {
            fs::copy_file(fs::path(path).concat(suffix), (scratch / "look.db").concat(suffix));
        }
    }
    try {
        const auto db = kind.open(scratch / "look.db");
        const std::vector<std::string> check = db->query("PRAGMA integrity_check;");
        if (check != std::vector<std::string>{"ok"}) {
            return {"DAMAGED: " + (check.empty() ? std::string("no answer") : check.front())};
        }
        return db->query("SELECT name FROM t ORDER BY id;");
    } catch (const std::exception &e) {
        return {std::string("DAMAGED: ") + e.what()};
    }
}

std::string summaryOf(const std::vector<std::string> &rows)
{
    return rows.empty() ? "nothing" : rows.size() == 1 ? rows.front()
                                                       : std::to_string(rows.size()) + " tracks, \"" + rows.front()
            + "\" to \"" + rows.back() + "\"";
}

enum class Stick
{
    OnlyTheLogIsNewer,  // the backup's very database, its later changes all in the -wal
    MovedOn,            // later changes in the database, and more in the -wal
    OneMoreChange,      // later changes in the database, and one more in the -wal
    AnotherLibrary,     // a database of its own, with a -wal
    HotJournal,         // stopped in the middle of a change, the old pages in the -journal
};

enum class How
{
    Restore,
    Exact,
    Clone,
};

const std::int64_t Mtime = 1'700'000'000;

struct Case
{
    fs::path root = seabass::testing::scratchRoot() / "seabass_restore_over_old_log";
    fs::path source = root / "source";
    fs::path target = root / "target";
    const Kind &kind;
    std::vector<std::string> backedUp;
    std::vector<std::string> before;
    BackupStickOptions backup;

    explicit Case(const Kind &of) : kind(of)
    {
        fs::remove_all(root);
        fs::create_directories((source / kind.relative).parent_path());
        fs::create_directories((target / kind.relative).parent_path());
        fs::create_directories(root / "work");
        writeFile(source / "Contents" / "a.mp3", pseudoRandom(9'000, 1), Mtime);
        backup.stickRoot = source;
        backup.archivePath = root / "Seabass Backups" / "STICK.zip";
        backup.stickIdentifier = "uuid";
        backup.stickLabel = "STICK";
    }
    ~Case()
    {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    Case(const Case &) = delete;
    Case &operator=(const Case &) = delete;

    std::vector<std::string> on(const fs::path &stick) const { return contentOf(kind, stick / kind.relative, root / "look"); }

    // The database at `work`, copied to `stick` while it is open, as after a pull.
    void copyOpen(const fs::path &work, const fs::path &stick, const std::string &log) const
    {
        for (const std::string &suffix : {std::string(), log}) {
            fs::copy_file(fs::path(work).concat(suffix), (stick / kind.relative).concat(suffix), fs::copy_options::overwrite_existing);
        }
        assert(fs::file_size((stick / kind.relative).concat(log)) > 4096);
    }

    // The database to back up, with later changes in a -wal of its own or without one.
    void makeSource(bool wal, bool withLog)
    {
        const fs::path work = root / "work" / "source.db";
        {
            const auto db = kind.open(work);
            if (wal) {
                db->query("PRAGMA journal_mode = WAL;");
            }
            fill(*db, "backed up", 300);
            if (withLog) {
                db->query("PRAGMA wal_autocheckpoint = 0;");
                db->query("PRAGMA wal_checkpoint(TRUNCATE);");
                db->exec("UPDATE t SET name = 'in the backup''s log ' || id WHERE id % 5 = 0;");
                copyOpen(work, source, "-wal");
                fs::last_write_time((source / kind.relative).concat("-wal"),
                                    seabass::infrastructure::stick_backup::fromUnixSeconds(Mtime));
            }
        }
        if (!withLog) {
            fs::copy_file(work, source / kind.relative);
        }
        fs::last_write_time(source / kind.relative, seabass::infrastructure::stick_backup::fromUnixSeconds(Mtime));
        backedUp = on(source);
        assert(backedUp.size() == 300);
    }

    void makeTarget(Stick stick)
    {
        const fs::path work = root / "work" / "target.db";
        if (stick != Stick::AnotherLibrary) {
            for (const char *suffix : {"", "-wal"}) {
                if (fs::exists((source / kind.relative).concat(suffix))) {
                    fs::copy_file((source / kind.relative).concat(suffix), fs::path(work).concat(suffix));
                }
            }
        }
        {
            const auto db = kind.open(work);
            if (stick == Stick::HotJournal) {
                db->query("PRAGMA journal_mode = DELETE;");
                db->exec("UPDATE t SET name = 'later ' || id WHERE id <= 200;");
                db->exec("PRAGMA synchronous = OFF; PRAGMA cache_size = 5;");
                db->exec("BEGIN; UPDATE t SET name = 'unfinished ' || id, filler = hex(zeroblob(160));");
            } else {
                db->query("PRAGMA journal_mode = WAL;");
                db->query("PRAGMA wal_autocheckpoint = 0;");
                if (stick == Stick::AnotherLibrary) {
                    fill(*db, "another", 500);
                    db->query("PRAGMA wal_checkpoint(TRUNCATE);");
                } else if (stick == Stick::MovedOn || stick == Stick::OneMoreChange) {
                    db->exec("INSERT INTO t(name, filler) SELECT 'more ' || id, filler FROM t;");
                    db->query("PRAGMA wal_checkpoint(TRUNCATE);");
                }
                if (stick == Stick::OneMoreChange) {
                    db->exec("UPDATE t SET name = 'renamed' WHERE id = 1;");
                } else {
                    db->exec("UPDATE t SET name = 'later ' || id WHERE id % 3 = 0; DELETE FROM t WHERE id BETWEEN 100 AND 180;");
                }
            }
            copyOpen(work, target, stick == Stick::HotJournal ? "-journal" : "-wal");
            if (stick == Stick::HotJournal) {
                db->exec("ROLLBACK;");
            }
        }
        fs::last_write_time(target / kind.relative,
                            seabass::infrastructure::stick_backup::fromUnixSeconds(
                                stick == Stick::OnlyTheLogIsNewer ? Mtime : Mtime + 86'400));
        if (stick == Stick::OnlyTheLogIsNewer) {
            assert(readFile(target / kind.relative) == readFile(source / kind.relative));
        }
        // The log is a live one: with it, the stick's database reads otherwise.
        before = on(target);
        assert(before.size() > 100 && before != backedUp);
    }

    void backUp() const { assert(BackupStick::execute(backup).status == BackupOutcomeStatus::Complete); }

    RestoreSummary restore(const fs::path &onto, bool exact = false) const
    {
        RestoreOptions options;
        options.archivePath = backup.archivePath;
        options.targetRoot = onto;
        options.exact = exact;
        return RestoreStickBackup::execute(options);
    }
};

bool hasLeftovers(const fs::path &stick)
{
    for (const auto &entry : fs::recursive_directory_iterator(stick)) {
        if (pathToUtf8(entry.path().filename()).find(".seabass-restore") != std::string::npos) {
            return true;
        }
    }
    return false;
}

void restoreOver(const Kind &kind, Stick stick, How how, const std::string &what)
{
    Case c(kind);
    c.makeSource(stick == Stick::OnlyTheLogIsNewer, false);
    c.makeTarget(stick);
    RestoreSummary summary;
    if (how == How::Clone) {
        CloneStickOptions clone;
        clone.backup = c.backup;
        clone.targetRoot = c.target;
        clone.targetLabel = c.backup.stickLabel;  // no covers to look at in this database
        summary = CloneStick::execute(clone).restore;
    } else {
        c.backUp();
        summary = c.restore(c.target, how == How::Exact);
    }
    const std::vector<std::string> after = c.on(c.target);
    const bool right = after == c.backedUp;
    const bool damaged = after.size() == 1 && after.front().rfind("DAMAGED", 0) == 0;
    const std::string label = kind.name + ", " + what + (how == How::Exact ? ", exact" : how == How::Clone ? ", clone" : "") + ": ";
    std::cout << label << (right ? "the backup's content" : summaryOf(after))
              << (right ? "" : after == c.before ? " (what the stick had before)" : damaged ? "" : " (a mixture)")
              << ", restore said "
              << (summary.status == RestoreSummary::Status::Restored ? "Restored" : "something else") << "\n";
    expect(right, label + "the restored database is whole and holds the backup's content");
    expect(summary.status == RestoreSummary::Status::Restored, label + "and it says Restored" + (summary.warnings.empty() ? "" : " (" + summary.warnings.front() + ")"));
    expect(!hasLeftovers(c.target), label + "nothing of the restore is left on the stick");
}

// The other way round: the backup has the log, the stick the same database without it.
void backupHasTheLog(const Kind &kind)
{
    for (const bool sameDatabase : {true, false}) {
        Case c(kind);
        c.makeSource(true, true);
        c.backUp();
        if (sameDatabase) {
            fs::copy_file(c.source / kind.relative, c.target / kind.relative);
            fs::last_write_time(c.target / kind.relative, fs::last_write_time(c.source / kind.relative));
            assert(c.on(c.target) != c.backedUp);
        } else {
            c.makeTarget(Stick::MovedOn);
        }
        const RestoreSummary summary = c.restore(c.target);
        expect(c.on(c.target) == c.backedUp && summary.status == RestoreSummary::Status::Restored,
               kind.name + ", the backup has a log, the stick " + (sameDatabase ? "the same database without it" : "one of its own")
                   + ": the backup's content (" + summaryOf(c.on(c.target)) + ")");
    }
}

// The stick is pulled at every step of putting the database in place: what
// it holds then never is a database with another one's log, and restoring
// again finishes it.
void stoppedAtEveryStep(const Kind &kind, Stick stick, bool withLog, const std::string &what)
{
    Case c(kind);
    c.makeSource(stick == Stick::OnlyTheLogIsNewer || withLog, withLog);
    c.backUp();
    c.makeTarget(stick);
    const std::string oldMain = readFile(c.target / kind.relative);
    const std::string newMain = readFile(c.source / kind.relative);
    int steps = 0;
    restoreDatabaseStepHookForTesting = [&](const fs::path &) {
        fs::copy(c.target, c.root / ("stopped" + std::to_string(++steps)),
                 fs::copy_options::recursive);
        for (const auto &entry : fs::recursive_directory_iterator(c.target)) {
            if (entry.is_regular_file()) {
                fs::last_write_time(c.root / ("stopped" + std::to_string(steps)) / entry.path().lexically_relative(c.target),
                                    entry.last_write_time());
            }
        }
    };
    c.restore(c.target);
    restoreDatabaseStepHookForTesting = nullptr;
    expect(steps >= 5, kind.name + ", " + what + ": stopped at " + std::to_string(steps) + " steps");
    for (int at = 1; at <= steps; ++at) {
        const fs::path stopped = c.root / ("stopped" + std::to_string(at));
        const std::string label = kind.name + ", " + what + ", stopped at step " + std::to_string(at) + " of " + std::to_string(steps) + ": ";
        const std::vector<std::string> now = c.on(stopped);
        const std::string main = readFile(stopped / kind.relative);
        bool logThere = false;
        bool logAside = false;
        for (const char *log : {"-wal", "-journal"}) {
            logThere = logThere || fs::exists((stopped / kind.relative).concat(log));
            logAside = logAside || fs::exists((stopped / kind.relative).concat(log).concat(".seabass-restore-aside"));
        }
        if (main == oldMain && !(main == newMain && !logThere && !logAside)) {
            expect(logThere ? now == c.before : logAside, label + "the old database has its log, or the log is kept aside");
        } else {
            expect(main == newMain, label + "it is the old database or the backup's");
            expect(logThere ? now == c.backedUp : (withLog || now == c.backedUp), label + "the backup's database has no other log");
        }
        const RestoreSummary again = c.restore(stopped);
        expect(c.on(stopped) == c.backedUp && again.status == RestoreSummary::Status::Restored && !hasLeftovers(stopped),
               label + "restoring again finishes it (" + summaryOf(c.on(stopped)) + ")");
    }
}

// Folders in the way of both names the old log could be moved to.
void logCannotBeMoved(const Kind &kind, Stick stick, bool withLog)
{
    const std::string log = stick == Stick::HotJournal ? "-journal" : "-wal";
    Case c(kind);
    c.makeSource(withLog, withLog);
    c.backUp();
    c.makeTarget(stick);
    for (const char *aside : {".seabass-restore-aside", ".seabass-restore-aside.2"}) {
        writeFile((c.target / kind.relative).concat(log).concat(aside) / "in the way", "x", Mtime);
    }
    const RestoreSummary summary = c.restore(c.target);
    const std::string label = kind.name + ", its " + log + " cannot be moved" + (withLog ? ", the backup has a log" : "") + ": ";
    expect(c.on(c.target) == c.before, label + "the stick's database is as it was (" + summaryOf(c.on(c.target)) + ")");
    expect(summary.status != RestoreSummary::Status::Restored && !summary.writeErrors.empty()
               && summary.writeErrors.front().find("could not restore") != std::string::npos,
           label + "said (" + (summary.writeErrors.empty() ? "nothing" : summary.writeErrors.front()) + ")");
}

// A backup made before #252 can hold a log without its database.
void onlyTheLogInTheBackup(const Kind &kind)
{
    Case c(kind);
    c.makeSource(true, true);
    c.makeTarget(Stick::MovedOn);
    fs::remove((c.target / kind.relative).concat("-wal"));
    c.before = c.on(c.target);
    fs::remove(c.source / kind.relative);
    BackupStick::execute(c.backup);
    const RestoreSummary summary = c.restore(c.target);
    expect(!summary.warnings.empty(), kind.name + ", only the log is in the backup: said");
    expect(c.on(c.target) == c.before,
           kind.name + ", only the log is in the backup: the stick's database is as it was (" + summaryOf(c.on(c.target)) + ")");
}

}  // namespace

int main()
{
    const Kind kinds[] = {{"m.db", fs::path("Engine Library") / "Database2" / "m.db", false},
                          {"exportLibrary.db", fs::path("PIONEER") / "rekordbox" / "exportLibrary.db", true}};
    for (const Kind &kind : kinds) {
        for (const How how : {How::Restore, How::Exact, How::Clone}) {
            restoreOver(kind, Stick::OnlyTheLogIsNewer, how, "only the -wal is newer");
            restoreOver(kind, Stick::MovedOn, how, "the stick moved on, with a -wal");
            restoreOver(kind, Stick::OneMoreChange, how, "the stick moved on, with one change in the -wal");
            restoreOver(kind, Stick::AnotherLibrary, how, "another library, with a -wal");
            restoreOver(kind, Stick::HotJournal, how, "a hot -journal");
        }
        backupHasTheLog(kind);
        for (const bool withLog : {false, true}) {
            const std::string own = withLog ? ", the backup has a log" : "";
            stoppedAtEveryStep(kind, Stick::MovedOn, withLog, "a -wal" + own);
            stoppedAtEveryStep(kind, Stick::HotJournal, withLog, "a hot -journal" + own);
            logCannotBeMoved(kind, Stick::MovedOn, withLog);
            logCannotBeMoved(kind, Stick::HotJournal, withLog);
        }
        stoppedAtEveryStep(kind, Stick::OnlyTheLogIsNewer, false, "only the -wal is newer");
        onlyTheLogInTheBackup(kind);
    }
    if (failures > 0) {
        std::cout << failures << " failed\n";
        return 1;
    }
    std::cout << "restore_over_old_log_test: ok\n";
    return 0;
}
