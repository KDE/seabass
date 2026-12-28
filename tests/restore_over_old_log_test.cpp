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
// stopped at any step, for a log that cannot be moved out of the way, for
// a drive that does not confirm what was done, and for a backup that could
// not read the log.

// Before sqlite3.h, whose macros have the names of its constants.
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"

#include <sqlite3.h>

#include <cassert>
#include <chrono>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/clone_stick.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/file_holders.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/settle_for_put_back.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/restore_aside_record.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "infrastructure/unreadable_for_testing.hpp"
#include "infrastructure/whole_file.hpp"
#include "scratch_path.hpp"
#include "stick_fixture.hpp"

using namespace seabass::application;
using namespace seabass::test_fixture;
namespace fs = std::filesystem;
namespace onelibrary = seabass::infrastructure::onelibrary;
using seabass::pathToUtf8;
using seabass::infrastructure::stick_backup::BackupStatus;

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

std::set<std::string> rowsOf(const fs::path &archive)
{
    using namespace seabass::infrastructure::stick_backup;
    PosixArchiveFile file(archive, PosixArchiveFile::OpenMode::ReadOnly);
    const auto reader = Zip64Reader::tryOpen(file);
    assert(reader);
    const auto manifest = BackupManifest::parse(reader->readEntryToString(*reader->findEntry(ManifestEntryName)));
    assert(manifest);
    std::set<std::string> rows;
    for (const ManifestRow &row : manifest->rows) {
        rows.insert(row.path);
    }
    return rows;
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

    RestorePreview preview(const fs::path &onto) const
    {
        RestoreOptions options;
        options.archivePath = backup.archivePath;
        options.targetRoot = onto;
        return RestoreStickBackup::preview(options);
    }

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
        RestoreOptions options;
        options.archivePath = c.backup.archivePath;
        options.targetRoot = c.target;
        const RestorePreview preview = RestoreStickBackup::preview(options);
        const std::size_t toWrite = preview.filesToWrite;
        // #499: named before it starts, as a library the restore replaces.
        const std::string log = pathToUtf8(kind.relative.filename()) + (stick == Stick::HotJournal ? "-journal" : "-wal");
        expect(preview.logNotes.size() == 1 && preview.logNotes.front().fate == RestoreLogNote::Fate::Replaced
                   && preview.logNotes.front().database == seabass::pathToGenericUtf8(kind.relative)
                   && preview.logNotes.front().logs == log
                   && logNoteSentence(preview.logNotes.front(), how == How::Exact).ends_with(
                       "The restore puts the backup's library in its place, and " + log + " goes with the old one."),
               kind.name + ", " + what + ": the preview names " + log + " and says it goes");
        summary = c.restore(c.target, how == How::Exact);
        expect(toWrite == 2 && summary.filesWritten == 2,
               kind.name + ", " + what + ": the preview counts the database (" + std::to_string(toWrite) + ", written "
                   + std::to_string(summary.filesWritten) + ")");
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

// A program opens the database of the stopped restore, whatever it is, and
// leaves a log of its own. Restoring again takes that one away too.
void newLogAfterStop(const Case &c, const fs::path &stopped, const std::string &label)
{
    const fs::path stick = c.root / "stopped, then used";
    fs::remove_all(stick);
    fs::copy(stopped, stick, fs::copy_options::recursive);
    const fs::path work = c.root / "work" / "used.db";
    for (const char *suffix : {"", "-wal", "-journal", "-shm"}) {
        fs::remove(fs::path(work).concat(suffix));
        if (fs::exists((stick / c.kind.relative).concat(suffix))) {
            fs::copy_file((stick / c.kind.relative).concat(suffix), fs::path(work).concat(suffix));
        }
    }
    try {
        const auto db = c.kind.open(work);
        db->query("PRAGMA journal_mode = WAL;");
        db->query("PRAGMA wal_autocheckpoint = 0;");
        db->exec("UPDATE t SET name = 'after the stop ' || id;");
        for (const char *suffix : {"-wal", "-journal", "-shm"}) {
            fs::remove((stick / c.kind.relative).concat(suffix));
        }
        c.copyOpen(work, stick, "-wal");
    } catch (const std::exception &) {
        return;  // a database without its hot journal: no program works on it
    }
    const RestoreSummary again = c.restore(stick);
    expect(c.on(stick) == c.backedUp && again.status == RestoreSummary::Status::Restored && !hasLeftovers(stick),
           label + "used, then restored again (" + summaryOf(c.on(stick)) + ")");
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
        if (!withLog) {
            newLogAfterStop(c, stopped, label);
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

bool saysAbout(const std::vector<std::string> &lines, const std::string &what)
{
    for (const std::string &line : lines) {
        if (line.find(what) != std::string::npos) {
            return true;
        }
    }
    return false;
}

// Everything the backup has is on the stick already, but for one thing beside the database.
void besideAnEqualDatabase(const Kind &kind)
{
    const auto equal = [&kind](Case &c) {
        c.makeSource(true, false);
        c.backUp();
        fs::remove_all(c.target);
        fs::copy(c.source, c.target, fs::copy_options::recursive);
        for (const fs::path &file : {kind.relative, fs::path("Contents") / "a.mp3"}) {
            fs::last_write_time(c.target / file, fs::last_write_time(c.source / file));
        }
    };
    const auto preview = [](const Case &c) {
        RestoreOptions options;
        options.archivePath = c.backup.archivePath;
        options.targetRoot = c.target;
        return RestoreStickBackup::preview(options).filesToWrite;
    };
    {
        Case c(kind);
        equal(c);
        writeFile((c.target / kind.relative).concat("-shm"), std::string(32'768, 's'), Mtime);
        const std::size_t toWrite = preview(c);
        const RestoreSummary summary = c.restore(c.target);
        expect(toWrite == 0 && summary.filesWritten == 0 && summary.status == RestoreSummary::Status::Restored && c.on(c.target) == c.backedUp,
               kind.name + ", only an -shm beside it: nothing to write");
    }
    for (const char *log : {"-wal", "-journal"}) {
        Case c(kind);
        equal(c);
        writeFile((c.target / kind.relative).concat(log), "", Mtime);
        const std::size_t toWrite = preview(c);
        const RestoreSummary summary = c.restore(c.target);
        // m.db's fingerprint knows of the empty log, and takes it for a change.
        expect((!kind.encrypted || (toWrite == 0 && summary.filesWritten == 0)) && summary.status == RestoreSummary::Status::Restored
                   && c.on(c.target) == c.backedUp,
               kind.name + ", an empty " + log + " beside it: as the backup holds it");
    }
    {
        // A link to itself: asking whether a file is there fails.
        Case c(kind);
        equal(c);
        const fs::path log = (c.target / kind.relative).concat("-wal");
        std::error_code ec;
        fs::create_symlink(log.filename(), log, ec);
        if (!ec) {
            const std::size_t toWrite = preview(c);
            const RestoreSummary summary = c.restore(c.target);
            expect(toWrite == 1 && summary.filesWritten == 1 && !fs::exists(fs::symlink_status(log)) && c.on(c.target) == c.backedUp
                       && summary.status == RestoreSummary::Status::Restored,
                   kind.name + ", the drive does not say whether a -wal is there: the database is written and the name is free");
        }
    }
}

// An exact restore stopped with the database in place, a program left a log since, then Carry On.
void carryOnWithANewLog(const Kind &kind)
{
    Case c(kind);
    c.makeSource(true, false);
    c.backUp();
    c.makeTarget(Stick::OnlyTheLogIsNewer);
    writeFile(c.target / "added.txt", "since", Mtime);
    RestoreOptions options;
    options.archivePath = c.backup.archivePath;
    options.targetRoot = c.target;
    options.exact = true;
    options.targetPartlyRestored = true;
    options.removableExtras = std::set<std::string>{};
    const RestoreSummary summary = RestoreStickBackup::execute(options);
    const std::string log = seabass::pathToGenericUtf8(kind.relative) + "-wal";
    expect(c.on(c.target) == c.backedUp && !fs::exists(c.target / (log)), kind.name + ", Carry On with a new log: the backup's content");
    expect(summary.keptAddedAfterStop == std::vector<std::string>{"added.txt"} && summary.keptChangedAfterStop.empty()
               && summary.keptWithChangedDatabase.empty(),
           kind.name + ", Carry On with a new log: only the file that is still there is named as kept ("
               + std::to_string(summary.keptAddedAfterStop.size()) + ")");
    expect(saysAbout(summary.extrasFound.value_or(std::vector<std::string>{}), log), kind.name + ", Carry On with a new log: the log was found");
}

// The backup did not read the whole stick. A log it lacks may be one it could not read.
void incompleteBackup(const Kind &kind)
{
    for (const bool exact : {false, true}) {
        const std::string how = exact ? ", exact" : "";
        {
            Case c(kind);
            c.makeSource(false, false);
            c.makeTarget(Stick::HotJournal);
            for (const char *suffix : {"", "-journal"}) {
                const fs::path from = (c.target / kind.relative).concat(suffix);
                const fs::path to = (c.source / kind.relative).concat(suffix);
                fs::copy_file(from, to, fs::copy_options::overwrite_existing);
                fs::last_write_time(to, fs::last_write_time(from));
            }
            c.backup.readLimitForTesting = [](const std::string &path) {
                return path.ends_with("-journal") ? std::optional<std::uint64_t>(100) : std::nullopt;
            };
            expect(!BackupStick::execute(c.backup).warnings.empty(), kind.name + ": the backup could not read everything");
            const RestoreSummary summary = c.restore(c.target, exact);
            expect(c.on(c.target) == c.before, kind.name + ", the backup could not read its -journal" + how
                       + ": the stick's database is as it was (" + summaryOf(c.on(c.target)) + ")");
            // A first backup takes a database with its log or not at all.
            const std::string main = seabass::pathToGenericUtf8(kind.relative);
            const std::set<std::string> held = rowsOf(c.backup.archivePath);
            expect(held.count(main) == 0 && held.count(main + "-journal") == 0 && summary.filesHeldBack == 0,
                   kind.name + ", the backup could not read its -journal" + how + ": the backup holds neither");
        }
        {
            Case c(kind);
            c.makeSource(true, false);
            c.makeTarget(Stick::OnlyTheLogIsNewer);
            c.backup.readLimitForTesting = [](const std::string &path) {
                return path.ends_with(".mp3") ? std::optional<std::uint64_t>(100) : std::nullopt;
            };
            expect(!BackupStick::execute(c.backup).warnings.empty(), kind.name + ": the backup could not read everything");
            const RestorePreview preview = c.preview(c.target);
            const RestoreSummary summary = c.restore(c.target, exact);
            // The backup notes the track it could not read, and nothing about the database: the log
            // came later (#484). m.db's fingerprint says so as well.
            expect(preview.filesHeldBack == 0 && summary.filesHeldBack == 0 && preview.filesUnchanged == 0 && summary.filesUnchanged == 0,
                   kind.name + ", the backup could not read a track" + how + ": the database is written, not held back ("
                       + std::to_string(preview.filesHeldBack) + " and " + std::to_string(preview.filesUnchanged) + ", then "
                       + std::to_string(summary.filesHeldBack) + " and " + std::to_string(summary.filesUnchanged) + ")");
            expect(c.on(c.target) == c.backedUp && !saysAbout(summary.warnings, "left as it is on this drive"),
                   kind.name + ", the backup could not read a track" + how + ": " + summaryOf(c.on(c.target)));
        }
        if (kind.encrypted) {
            // An update that could not read the database keeps its old copy, and notes it: the log on the
            // stick may be one it missed. (m.db is read as a set, and never by halves.)
            Case c(kind);
            c.makeSource(true, false);
            c.makeTarget(Stick::OnlyTheLogIsNewer);
            c.backUp();
            fs::last_write_time(c.source / kind.relative, seabass::infrastructure::stick_backup::fromUnixSeconds(Mtime + 60));
            c.backup.readLimitForTesting = [&kind](const std::string &path) {
                return path == seabass::pathToGenericUtf8(kind.relative) ? std::optional<std::uint64_t>(100) : std::nullopt;
            };
            expect(!BackupStick::execute(c.backup).warnings.empty(), kind.name + ": the update could not read the database");
            const RestorePreview preview = c.preview(c.target);
            const RestoreSummary summary = c.restore(c.target, exact);
            expect(preview.filesHeldBack == 1 && summary.filesHeldBack == 1 && c.on(c.target) == c.before
                       && saysAbout(summary.warnings, "left as it is on this drive"),
                   kind.name + ", the update could not read the database" + how + ": left as it is, held back, and said ("
                       + summaryOf(c.on(c.target)) + ")");
            // #499: and said before it started, with what helps.
            const std::string sentence = preview.logNotes.size() == 1 ? logNoteSentence(preview.logNotes.front(), exact) : "";
            expect(preview.logNotes.size() == 1 && preview.logNotes.front().fate == RestoreLogNote::Fate::LeftUnread
                       && sentence == "In OneLibrary (PIONEER/rekordbox/exportLibrary.db), the last changes were not finished: "
                                      "exportLibrary.db-wal lies beside it. The restore leaves this library as it is, because "
                                      + preview.extrasStay + ", so Seabass cannot tell whether the library needs it. To finish "
                                      "the changes, put the stick into the player or open it in rekordbox, and eject it properly "
                                      "before you restore."
                       && !preview.extrasStay.empty(),
                   kind.name + ", the update could not read the database" + how + ": the preview says so (" + sentence + ")");
        }
    }
}

// What a restore before #480 left: the backup's database beside the old log of another one. An incomplete
// backup leaves Device Library Plus's as it is, however often, and says what does help.
void incompleteBackupOverTheOldDamage(const Kind &kind)
{
    Case c(kind);
    c.makeSource(true, false);
    c.makeTarget(Stick::AnotherLibrary);
    fs::copy_file(c.source / kind.relative, c.target / kind.relative, fs::copy_options::overwrite_existing);
    fs::last_write_time(c.target / kind.relative, fs::last_write_time(c.source / kind.relative));
    const std::string log = readFile((c.target / kind.relative).concat("-wal"));
    // An update that could not read the database: the old log beside it may be one it missed.
    c.backUp();
    fs::last_write_time(c.source / kind.relative, seabass::infrastructure::stick_backup::fromUnixSeconds(Mtime + 60));
    c.backup.readLimitForTesting = [&kind](const std::string &path) {
        return path == seabass::pathToGenericUtf8(kind.relative) || path.ends_with(".mp3") ? std::optional<std::uint64_t>(100)
                                                                                          : std::nullopt;
    };
    BackupStick::execute(c.backup);
    const std::string label = kind.name + ", an incomplete backup over the old damage";
    for (const char *time : {": ", ", again: "}) {
        const RestoreSummary summary = c.restore(c.target);
        if (!kind.encrypted) {
            expect(c.on(c.target) == c.backedUp, label + time + "the backup's content");
            continue;
        }
        expect(readFile(c.target / kind.relative) == readFile(c.source / kind.relative)
                   && readFile((c.target / kind.relative).concat("-wal")) == log,
               label + time + "both files are as they were");
        expect(summary.status != RestoreSummary::Status::Restored && summary.filesHeldBack == 1
                   && saysAbout(summary.warnings, "back it up first, then empty it and restore again"),
               label + time + "said what to do");
    }
    fs::remove_all(c.target);
    fs::create_directories(c.target);
    c.restore(c.target);
    expect(c.on(c.target) == c.backedUp, label + ", then emptied: the backup's content");
}

// A log that is held back writes nothing: the last Sync's record stays, and the preview counts no file.
void heldBackLogWritesNothing(const Kind &kind)
{
    for (const bool exact : {false, true}) {
        Case c(kind);
        c.makeSource(true, true);
        c.makeTarget(Stick::MovedOn);
        fs::copy(c.source / "Contents", c.target / "Contents", fs::copy_options::recursive);
        fs::last_write_time(c.target / "Contents" / "a.mp3", fs::last_write_time(c.source / "Contents" / "a.mp3"));
        fs::remove(c.source / kind.relative);
        const BackupStickOutcome backedUp = BackupStick::execute(c.backup);
        const fs::path record = seabass::infrastructure::paths::stickRekordboxBaseline(c.target);
        writeFile(record, "the last Sync", Mtime);
        const RestorePreview preview = c.preview(c.target);
        const RestoreSummary summary = c.restore(c.target, exact);
        const std::string label = kind.name + ", only the log is in the backup" + (exact ? ", exact: " : ": ");
        expect(backedUp.warnings.empty() && preview.extrasStay.empty(), label + "the backup is complete");
        expect(preview.filesHeldBack == 1 && summary.filesHeldBack == 1, label + "counted as held back");
        // #499: the stick's database is named, and an exact restore leaves it too.
        expect(preview.logNotes.size() == 1 && preview.logNotes.front().fate == RestoreLogNote::Fate::NotInBackup
                   && !preview.logNotes.front().exactRemoves
                   && logNoteSentence(preview.logNotes.front(), exact).find("so the restore leaves it as it is.") != std::string::npos,
               label + "the preview names the stick's database and says it stays");
        if (exact) {
            const std::size_t found = summary.extrasFound.value_or(std::vector<std::string>{}).size();
            expect(preview.extras == found, label + "the preview counts what is removed (" + std::to_string(preview.extras) + ", found "
                                                + std::to_string(found) + ")");
        }
        expect(c.on(c.target) == c.before, label + "the stick's database and its log are as they were");
        expect(preview.filesToWrite == 0 && preview.bytesToWrite == 0 && summary.filesWritten == 0, label + "nothing to write ("
                   + std::to_string(preview.filesToWrite) + ")");
        // An exact restore removes it as a file the backup does not have.
        expect(exact || fs::exists(record), label + "the record of the last Sync stays");
        expect(saysAbout(summary.warnings, "the backup has no database to go with this log"), label + "said what to do");
    }
}

// The drive does not confirm that the old log was moved, or that the new database is in its place.
void driveDoesNotConfirm(const Kind &kind, Stick stick)
{
    const std::string log = stick == Stick::HotJournal ? "-journal" : "-wal";
    for (const bool placed : {false, true}) {
        Case c(kind);
        c.makeSource(false, false);
        c.backUp();
        c.makeTarget(stick);
        const std::string newMain = readFile(c.source / kind.relative);
        const fs::path main = c.target / kind.relative;
        const fs::path aside = fs::path(main).concat(log).concat(".seabass-restore-aside");
        bool failed = false;
        seabass::infrastructure::setDirectorySyncFailureForTests([&](const std::string &folder) -> std::error_code {
            if (failed || folder != pathToUtf8(main.parent_path()) || !fs::exists(aside) || fs::exists(fs::path(main).concat(log))
                || (readFile(main) == newMain) != placed) {
                return {};
            }
            failed = true;
            return std::make_error_code(std::errc::io_error);
        });
        const RestoreSummary summary = c.restore(c.target);
        seabass::infrastructure::setDirectorySyncFailureForTests({});
        const std::string label = kind.name + ", its " + log + ", the drive does not confirm " + (placed ? "the new database: " : "the moved log: ");
        expect(failed, label + "it was asked");
        expect(summary.status != RestoreSummary::Status::Restored, label + "not called restored");
        if (placed) {
            expect(summary.databasesNotConfirmed == 1, label + "the restore is not finished");
            expect(c.on(c.target) == c.backedUp && fs::exists(aside) && saysAbout(summary.warnings, "did not confirm") && summary.warnings.size() == 1,
                   label + "the old log is kept aside, and said once (" + std::to_string(summary.warnings.size()) + ")");
        } else {
            expect(c.on(c.target) == c.before && !hasLeftovers(c.target) && saysAbout(summary.writeErrors, "did not confirm"),
                   label + "the stick's database is as it was, and said (" + summaryOf(c.on(c.target)) + ")");
        }
        const RestoreSummary again = c.restore(c.target);
        expect(c.on(c.target) == c.backedUp && again.status == RestoreSummary::Status::Restored && !hasLeftovers(c.target),
               label + "restoring again finishes it");
    }
}

// Cancelled while the database is written: its own log still follows, the next file does not.
void cancelledInTheSet(const Kind &kind)
{
    Case c(kind);
    c.makeSource(true, true);
    const fs::path next = kind.relative.parent_path() / "zz.db";
    fs::copy_file(c.source / kind.relative, c.source / next);
    c.backUp();
    c.makeTarget(Stick::MovedOn);
    RestoreOptions options;
    options.archivePath = c.backup.archivePath;
    options.targetRoot = c.target;
    options.cancel = CancellationToken();
    restoreDatabaseStepHookForTesting = [&](const fs::path &) { options.cancel.cancel(); };
    const RestoreSummary summary = RestoreStickBackup::execute(options);
    restoreDatabaseStepHookForTesting = nullptr;
    expect(c.on(c.target) == c.backedUp, kind.name + ", cancelled while it was written: it has its own log (" + summaryOf(c.on(c.target)) + ")");
    expect(summary.status == RestoreSummary::Status::Cancelled && !fs::exists(c.target / next), kind.name + ", cancelled while it was written: stopped after it");
}

BackupStatus statusOf(const fs::path &archive)
{
    using namespace seabass::infrastructure::stick_backup;
    PosixArchiveFile file(archive, PosixArchiveFile::OpenMode::ReadOnly);
    const auto reader = Zip64Reader::tryOpen(file);
    assert(reader);
    const auto manifest = BackupManifest::parse(reader->readEntryToString(*reader->findEntry(ManifestEntryName)));
    assert(manifest);
    return manifest->status;
}

// A restore really stopped at every step, then what a person does next:
// back up the stick to the same archive, restore again with that backup,
// back up once more (#481). The backup never holds a database without its
// log or calls a stick in that state complete, and the second restore
// finishes the first.
void stoppedRestoreThenBackUp(const Kind &kind, Stick stick, bool withLog, const std::string &what)
{
    Case c(kind);
    c.makeSource(stick == Stick::OnlyTheLogIsNewer || withLog, withLog);
    c.backUp();
    c.makeTarget(stick);
    int steps = 0;
    restoreDatabaseStepHookForTesting = [&](const fs::path &) {
        const fs::path stopped = c.root / ("stopped" + std::to_string(++steps));
        fs::copy(c.target, stopped, fs::copy_options::recursive);
        for (const auto &entry : fs::recursive_directory_iterator(c.target)) {
            if (entry.is_regular_file()) {
                fs::last_write_time(stopped / entry.path().lexically_relative(c.target), entry.last_write_time());
            }
        }
    };
    c.restore(c.target);
    restoreDatabaseStepHookForTesting = nullptr;
    expect(steps >= 5, kind.name + ", " + what + ", then backed up: stopped at " + std::to_string(steps) + " steps");
    const auto heldIn = [&c](const fs::path &archive) {
        const fs::path look = c.root / "held";
        fs::remove_all(look);
        fs::create_directories(look);
        RestoreOptions options;
        options.archivePath = archive;
        options.targetRoot = look;
        RestoreStickBackup::execute(options);
        return c.on(look);
    };
    for (int at = 1; at <= steps; ++at) {
        const fs::path stopped = c.root / ("stopped" + std::to_string(at));
        const std::string label = kind.name + ", " + what + ", stopped at step " + std::to_string(at) + " of "
            + std::to_string(steps) + ", then backed up: ";
        const fs::path archive = c.root / ("archive" + std::to_string(at)) / "STICK.zip";
        fs::create_directories(archive.parent_path());
        fs::copy_file(c.backup.archivePath, archive);
        BackupStickOptions options = c.backup;
        options.stickRoot = stopped;
        options.archivePath = archive;
        const std::vector<std::string> onStick = c.on(stopped);
        const BackupStickOutcome first = BackupStick::execute(options);
        const std::vector<std::string> held = heldIn(archive);
        expect(held == c.backedUp || held == c.before,
               label + "the backup holds a whole database, the backup's or the stick's (" + summaryOf(held) + ")");
        expect(statusOf(archive) != BackupStatus::Complete || held == onStick,
               label + "it is called complete only when it holds what the stick has (" + summaryOf(onStick) + ")");
        if (onStick != c.backedUp && onStick != c.before) {
            expect(statusOf(archive) != BackupStatus::Complete && !first.unfinishedRestore.empty(),
                   label + "a stick without its database's log is not called complete, and the way out is said");
            // The very backup the restore was writing: it keeps that library whole.
            expect(held == c.backedUp, label + "the backup that was being restored still holds its library whole");
        }
        if (onStick == c.before) {
            // Still streaming the new database: the old set is whole (R2).
            expect(statusOf(archive) == BackupStatus::Complete && first.unfinishedRestore.empty(),
                   label + "the old set still whole, it is backed up as complete"
                       + (first.warnings.empty() ? "" : " (" + first.warnings.front() + ")"));
        }
        RestoreOptions again;
        again.archivePath = archive;
        again.targetRoot = stopped;
        const RestoreSummary restored = RestoreStickBackup::execute(again);
        expect(c.on(stopped) == held && !hasLeftovers(stopped),
               label + "restoring again with that backup finishes the stick (" + summaryOf(c.on(stopped)) + ", "
                   + (restored.warnings.empty() ? std::string("no warning") : restored.warnings.front()) + ")");
        const BackupStickOutcome second = BackupStick::execute(options);
        expect(second.unfinishedRestore.empty() && statusOf(archive) == BackupStatus::Complete && heldIn(archive) == held,
               label + "and the next backup is complete" + (second.warnings.empty() ? "" : " (" + second.warnings.front() + ")"));
    }
}

// The database goes in and its log cannot be written: a folder stands
// where the log goes. The restore leaves the mark that the database stands
// without its log, and the next backup keeps the copy it had (R1).
void logCannotBeWritten(const Kind &kind, bool exact)
{
    Case c(kind);
    c.makeSource(true, true);
    c.backUp();
    c.makeTarget(Stick::MovedOn);
    const fs::path log = fs::path(c.target / kind.relative).concat("-wal");
    restoreDatabaseStepHookForTesting = [&](const fs::path &destination) {
        if (destination == log && !fs::is_directory(log)) {
            fs::remove(log);
            fs::create_directories(log / "in the way");
        }
    };
    const RestoreSummary restored = c.restore(c.target, exact);
    restoreDatabaseStepHookForTesting = nullptr;
    const std::string label = kind.name + (exact ? ", an exact restore" : ", a restore") + ", the log cannot be written: ";
    expect(!restored.writeErrors.empty(), label + "the restore says so");
    expect(fs::is_regular_file(fs::path(log).concat(".seabass-restore-tmp")),
           label + "the mark that the database stands without its log is left");
    fs::remove_all(log);
    BackupStickOptions options = c.backup;
    options.stickRoot = c.target;
    const BackupStickOutcome first = BackupStick::execute(options);
    RestoreOptions look;
    look.archivePath = options.archivePath;
    look.targetRoot = c.root / "held";
    fs::create_directories(look.targetRoot);
    RestoreStickBackup::execute(look);
    expect(c.on(look.targetRoot) == c.backedUp && statusOf(options.archivePath) != BackupStatus::Complete
               && !first.unfinishedRestore.empty(),
           label + "the next backup keeps its copy, and says the restore did not finish");
    c.restore(c.target, exact);
    expect(c.on(c.target) == c.backedUp && !hasLeftovers(c.target), label + "restoring again finishes the stick");
    const BackupStickOutcome second = BackupStick::execute(options);
    expect(second.unfinishedRestore.empty() && statusOf(options.archivePath) == BackupStatus::Complete,
           label + "and the next backup is complete");
}

// A restore placed the database and not its log, and left the mark. A
// second restore stops at any step, or fails on the database: the mark
// stays until the log is written, and a backup never takes the database
// without it (A-M1).
void secondRestoreStopsOrFails(const Kind &kind, bool fails)
{
    Case c(kind);
    c.makeSource(true, true);
    c.backUp();
    c.makeTarget(Stick::MovedOn);
    const fs::path main = c.target / kind.relative;
    const fs::path log = fs::path(main).concat("-wal");
    const fs::path mark = fs::path(log).concat(".seabass-restore-tmp");
    restoreDatabaseStepHookForTesting = [&](const fs::path &destination) {
        if (destination == log && !fs::is_directory(log)) {
            fs::remove(log);
            fs::create_directories(log / "in the way");
        }
    };
    c.restore(c.target);
    restoreDatabaseStepHookForTesting = nullptr;
    fs::remove_all(log);
    assert(fs::is_regular_file(mark));
    // The database since touched, so the second restore writes it again.
    fs::last_write_time(main, seabass::infrastructure::stick_backup::fromUnixSeconds(Mtime + 7));
    const std::string label0 = kind.name + ", a second restore " + (fails ? "fails on the database" : "stops");
    std::vector<fs::path> stops;
    if (fails) {
        const fs::path inTheWay = fs::path(main).concat(".seabass-restore-tmp");
        fs::create_directories(inTheWay / "in the way");
        const RestoreSummary second = c.restore(c.target);
        fs::remove_all(inTheWay);
        expect(!second.writeErrors.empty(), label0 + ": the restore says so");
        expect(fs::is_regular_file(mark), label0 + ": the mark stays");
        stops.push_back(c.target);
    } else {
        int steps = 0;
        restoreDatabaseStepHookForTesting = [&](const fs::path &) {
            const fs::path stopped = c.root / ("second" + std::to_string(++steps));
            fs::copy(c.target, stopped, fs::copy_options::recursive);
            for (const auto &entry : fs::recursive_directory_iterator(c.target)) {
                if (entry.is_regular_file()) {
                    fs::last_write_time(stopped / entry.path().lexically_relative(c.target), entry.last_write_time());
                }
            }
            stops.push_back(stopped);
        };
        c.restore(c.target);
        restoreDatabaseStepHookForTesting = nullptr;
        expect(steps >= 3, label0 + ": stopped at " + std::to_string(steps) + " steps");
    }
    for (std::size_t at = 0; at < stops.size(); ++at) {
        const fs::path &stopped = stops[at];
        const std::string label = label0 + (fails ? "" : " at step " + std::to_string(at + 1) + " of " + std::to_string(stops.size()))
            + ", then backed up: ";
        const fs::path archive = c.root / ("again" + std::to_string(at)) / "STICK.zip";
        fs::create_directories(archive.parent_path());
        fs::copy_file(c.backup.archivePath, archive);
        BackupStickOptions options = c.backup;
        options.stickRoot = stopped;
        options.archivePath = archive;
        const std::vector<std::string> onStick = c.on(stopped);
        const BackupStickOutcome first = BackupStick::execute(options);
        const fs::path look = c.root / "held";
        fs::remove_all(look);
        fs::create_directories(look);
        RestoreOptions held;
        held.archivePath = archive;
        held.targetRoot = look;
        RestoreStickBackup::execute(held);
        expect(c.on(look) == c.backedUp, label + "the backup still holds the library whole (" + summaryOf(c.on(look)) + ")");
        expect(onStick == c.backedUp || (statusOf(archive) != BackupStatus::Complete && !first.unfinishedRestore.empty()),
               label + "a database without its log is not called complete, and the way out is said");
        RestoreOptions again;
        again.archivePath = archive;
        again.targetRoot = stopped;
        RestoreStickBackup::execute(again);
        expect(c.on(stopped) == c.backedUp && !hasLeftovers(stopped), label + "restoring again finishes the stick");
        const BackupStickOutcome second = BackupStick::execute(options);
        expect(second.unfinishedRestore.empty() && statusOf(archive) == BackupStatus::Complete,
               label + "and the next backup is complete");
    }
}

// A restore placed the database and not its log; a restore from another
// backup, without that database, leaves the mark (S1).
void anotherBackupLeavesTheMark(const Kind &kind)
{
    Case c(kind);
    c.makeSource(true, true);
    c.backUp();
    c.makeTarget(Stick::MovedOn);
    const fs::path log = fs::path(c.target / kind.relative).concat("-wal");
    const fs::path mark = fs::path(log).concat(".seabass-restore-tmp");
    restoreDatabaseStepHookForTesting = [&](const fs::path &destination) {
        if (destination == log && !fs::is_directory(log)) {
            fs::remove(log);
            fs::create_directories(log / "in the way");
        }
    };
    c.restore(c.target);
    restoreDatabaseStepHookForTesting = nullptr;
    fs::remove_all(log);
    assert(fs::is_regular_file(mark));
    BackupStickOptions other = c.backup;
    // Outside the case's folder, which the next cases below start afresh.
    const fs::path otherRoot = seabass::testing::scratchRoot() / "seabass_restore_over_old_log_other";
    fs::remove_all(otherRoot);
    other.stickRoot = otherRoot / "other";
    other.archivePath = otherRoot / "Other Backups" / "STICK.zip";
    writeFile(other.stickRoot / "Contents" / "b.mp3", pseudoRandom(5'000, 3), Mtime);
    assert(BackupStick::execute(other).status == BackupOutcomeStatus::Complete);
    RestoreOptions options;
    options.archivePath = other.archivePath;
    options.targetRoot = c.target;
    const RestoreSummary restored = RestoreStickBackup::execute(options);
    const std::string label = kind.name + ", a restore from a backup without the database: ";
    expect(fs::is_regular_file(mark), label + "the mark stays");
    const std::string markName = seabass::pathToGenericUtf8(kind.relative) + "-wal.seabass-restore-tmp";
    expect(saysAbout(restored.warnings, markName + " was kept"), label + "and it is named");

    // The old log moved aside with a record of the database there, and a
    // mark: the restore puts the log back, and the mark goes with it.
    Case d(kind);
    d.makeSource(true, true);
    d.makeTarget(Stick::MovedOn);
    const fs::path dLog = fs::path(d.target / kind.relative).concat("-wal");
    const fs::path aside = fs::path(dLog).concat(".seabass-restore-aside");
    seabass::infrastructure::writeFileDurablyAtomic(
        pathToUtf8(seabass::infrastructure::stick_backup::asideRecordPath(aside)),
        seabass::infrastructure::stick_backup::mainFileRecord(d.target / kind.relative));
    fs::rename(dLog, aside);
    writeFile(fs::path(dLog).concat(".seabass-restore-tmp"), std::string(), Mtime);
    options.targetRoot = d.target;
    RestoreStickBackup::execute(options);
    expect(d.on(d.target) == d.before && !hasLeftovers(d.target),
           kind.name + ", the old log put back beside its database: the mark goes too");

    // An exact restore removes the database, and its mark with it.
    Case e(kind);
    e.makeSource(true, true);
    e.makeTarget(Stick::MovedOn);
    writeFile(fs::path(e.target / kind.relative).concat("-wal.seabass-restore-tmp"), std::string(), Mtime);
    options.targetRoot = e.target;
    options.exact = true;
    RestoreStickBackup::execute(options);
    expect(!fs::exists(e.target / kind.relative) && !hasLeftovers(e.target),
           kind.name + ", an exact restore without the database: it goes, and its mark with it");
    fs::remove_all(otherRoot);
}

// The database on the stick is the backup's, a log a stopped restore moved
// aside still matches it, and a program has written a new log since. The
// backup keeps its copy and leaves it to a restore, which writes it; the
// next backup is complete. No circle (S2).
void stoppedRestoreThenANewLog(const Kind &kind)
{
    Case c(kind);
    c.makeSource(true, false);
    c.backUp();
    const fs::path work = c.root / "work" / "used.db";
    fs::copy_file(c.source / kind.relative, work);
    fs::copy_file(c.source / kind.relative, c.target / kind.relative);
    const fs::path aside = fs::path(c.target / kind.relative).concat("-wal.seabass-restore-aside");
    writeFile(aside, pseudoRandom(4'000, 7), Mtime);
    seabass::infrastructure::writeFileDurablyAtomic(
        pathToUtf8(seabass::infrastructure::stick_backup::asideRecordPath(aside)),
        seabass::infrastructure::stick_backup::mainFileRecord(c.target / kind.relative));
    {
        const auto db = kind.open(work);
        db->query("PRAGMA journal_mode = WAL;");
        db->query("PRAGMA wal_autocheckpoint = 0;");
        db->exec("UPDATE t SET name = 'after the stop ' || id WHERE id % 7 = 0;");
        fs::copy_file(fs::path(work).concat("-wal"), (c.target / kind.relative).concat("-wal"));
    }
    const std::string label = kind.name + ", a stopped restore's aside, then a new log: ";
    expect(!seabass::infrastructure::stick_backup::asideRecordNamesAnotherFile(c.target / kind.relative, aside),
           label + "the aside still names the database there");
    BackupStickOptions options = c.backup;
    options.stickRoot = c.target;
    const BackupStickOutcome first = BackupStick::execute(options);
    expect(!first.unfinishedRestore.empty() && statusOf(options.archivePath) != BackupStatus::Complete,
           label + "the backup says the restore did not finish");
    const RestoreSummary restored = c.restore(c.target);
    expect(c.on(c.target) == c.backedUp && !hasLeftovers(c.target),
           label + "restoring again writes the backup's database (" + summaryOf(c.on(c.target)) + ", "
               + (restored.warnings.empty() ? std::string("no warning") : restored.warnings.front()) + ")");
    const BackupStickOutcome second = BackupStick::execute(options);
    expect(second.unfinishedRestore.empty() && statusOf(options.archivePath) == BackupStatus::Complete,
           label + "and the next backup is complete" + (second.warnings.empty() ? "" : " (" + second.warnings.front() + ")"));
}

// Asked once SQLite has the database open: with a no, and with a database
// that cannot be read, nothing is read into it, and its log stays (#500). Nor
// has the open itself written anything by the time it asks, which is when the
// undo notes that it may have (#523).
void settledOnlyWithAYes(const Kind &kind)
{
    using namespace seabass::infrastructure;
    for (const auto &[unread, suffix] : {std::pair{false, "-wal"}, std::pair{true, "-wal"}, std::pair{false, "-journal"}}) {
        const bool hot = std::string(suffix) == "-journal";
        const std::string what = kind.name + ", " + suffix + (unread ? ", one that cannot be read" : ", a no once it is open") + ": ";
        Case c(kind);
        const fs::path db = c.root / "work" / "settle.db";
        const fs::path log = fs::path(db).concat(suffix);
        {
            const fs::path work = c.root / "work" / "open.db";
            const auto open = kind.open(work);
            if (hot) {
                // Copied in the middle of a transaction that has written.
                fill(*open, "a track", 500);
                open->exec("PRAGMA synchronous = OFF; PRAGMA cache_size = 5;");
                open->exec("BEGIN; UPDATE t SET name = 'unfinished ' || id, filler = hex(zeroblob(160));");
            } else {
                open->query("PRAGMA journal_mode = WAL;");
                open->query("PRAGMA wal_autocheckpoint = 0;");
                fill(*open, "in the log", 50);
            }
            for (const char *part : {"", suffix}) {
                fs::copy_file(fs::path(work).concat(part), fs::path(db).concat(part));
            }
        }
        const auto listed = [&] {
            std::set<fs::path> names;
            for (const auto &entry : fs::directory_iterator(db.parent_path())) {
                names.insert(entry.path().filename());
            }
            return names;
        };
        const auto namesBefore = listed();
        const auto timeBefore = std::pair{fs::last_write_time(db), fs::last_write_time(log)};
        bool untouched = true;
        const std::string dbBefore = readFile(db);
        const std::string logBefore = readFile(log);
        int asked = 0;
        SettleTry how;
        std::string why;
        if (unread) {
            fileIsUnreadableForTesting() = [&](const std::string &file) { return file == pathToUtf8(db); };
        }
        const bool settled = settleSidecarsInPlace(db, why, &how, [&] {
            ++asked;
            untouched = readFile(db) == dbBefore && readFile(log) == logBefore && listed() == namesBefore;
            return false;
        });
        fileIsUnreadableForTesting() = nullptr;
        untouched = untouched && listed() == namesBefore
                    && timeBefore == std::pair{fs::last_write_time(db), fs::last_write_time(log)};
        expect(sidecarHasContent(log), what + "the log is one SQLite would act on");
        expect(untouched, what + "the open wrote nothing, neither to them nor beside them");
        expect(!settled && asked == (unread ? 0 : 1), what + "not settled, asked " + std::to_string(asked) + " times: " + why);
        expect(how.busy && !how.mayHaveWritten, what + "to try again, and nothing was written");
        expect(!logBefore.empty() && readFile(db) == dbBefore && readFile(log) == logBefore, what + "both are as they were");
    }
}

// A virus scanner has the emptied journal for a moment: it holds nothing.
void emptiedJournalHeldForAMoment(const Kind &kind)
{
    using namespace seabass::infrastructure;
    using Clock = std::chrono::steady_clock;
    for (const auto time : {std::chrono::seconds(1), std::chrono::seconds(60)}) {
        Case c(kind);
        const fs::path db = c.root / "work" / "scanned.db";
        const fs::path log = fs::path(db).concat("-journal");
        fill(*kind.open(db), "a track", 5);
        writeFile(log, std::string(512, '\0'), Mtime);
        const auto until = Clock::now() + time;
        const auto held = [&](const std::string &file) { return file == pathToUtf8(log) && Clock::now() < until; };
        fileIsUnreadableForTesting() = held;
        fileIsOpenForTesting() = held;
        std::string why;
        const bool settled = settleSidecarsInPlace(db, why);
        fileIsUnreadableForTesting() = nullptr;
        fileIsOpenForTesting() = nullptr;
        const bool brief = time == std::chrono::seconds(1);
        expect(settled == brief, std::string("an emptied journal held ") + (brief ? "for a moment is waited for" : "for long is not known to be empty")
                                     + ": " + why);
    }
}

// Another program has the database open and shares it, as SQLite and so
// Engine DJ does (#520), while a log lies beside it. It writes the database
// and lets go, the log as it was. The put-back leaves the database to it, and
// the log where it is: that program may have been in the middle of using it
// (a -journal that repairs a half-written database, a -wal partly folded in),
// so it is not known to be of an older one.
// While it has the database, a read of it may fail for another reason than
// sharing (a bad block, a byte range lock, a file that shrinks): still a
// program that shares it.
enum class ReadFails { Never, WhileHeld, AfterTheLook };
// `suffix`: "-wal", or "-journal" for a hot one, copied in the middle of a
// transaction that has written.
void sharedHolderKeepsItsLog(const Kind &kind, ReadFails readFails, const std::string &suffix = "-wal")
{
    using namespace seabass::infrastructure;
    const bool hot = suffix == "-journal";
    Case c(kind);
    const fs::path db = c.root / "work" / "shared.db";
    const fs::path log = fs::path(db).concat(suffix);
    {
        const fs::path work = c.root / "work" / "open.db";
        const auto open = kind.open(work);
        if (hot) {
            fill(*open, "a track", 500);
            open->exec("PRAGMA synchronous = OFF; PRAGMA cache_size = 5;");
            open->exec("BEGIN; UPDATE t SET name = 'unfinished ' || id, filler = hex(zeroblob(160));");
        } else {
            open->query("PRAGMA journal_mode = WAL;");
            open->query("PRAGMA wal_autocheckpoint = 0;");
            fill(*open, "in the log", 50);
        }
        for (const std::string part : {std::string(), suffix}) {
            fs::copy_file(fs::path(work).concat(part), fs::path(db).concat(part));
        }
    }
    const std::string logBefore = readFile(log);
    std::string theirs = readFile(db);
    theirs[theirs.size() / 2] = static_cast<char>(theirs[theirs.size() / 2] ^ 0x5A);
    // It has the database until its sixth question, writes it then and lets go.
    int asked = 0;
    whoHasOpenForTesting() = [&](const std::string &file) -> std::optional<FileHolders> {
        if (file != pathToUtf8(db) || asked > 6) {
            return FileHolders{FileHolders::Answer::Nobody, {}};
        }
        if (++asked > 6) {
            writeFile(db, theirs, Mtime + 60);
            return FileHolders{FileHolders::Answer::Nobody, {}};
        }
        return FileHolders{FileHolders::Answer::Others, {{4242, "Engine DJ"}}};
    };
    if (readFails != ReadFails::Never) {
        // Not up to the question at which it lets go: a read that fails
        // right before the program writes and lets go counts as no sharing
        // (rollback_cut_off_test case 17).
        const int from = readFails == ReadFails::AfterTheLook ? 2 : 0;
        readStopsAtForTesting() = [&, from](const std::string &file) -> std::optional<std::size_t> {
            return file == pathToUtf8(db) && asked >= from && asked <= 4 ? std::optional<std::size_t>(0) : std::nullopt;
        };
    }
    DatabasePutBack putBack;
    putBack.target = db;
    putBack.stickGone = [] { return false; };
    putBack.writeTo = [](const std::string &path) {
        writeFile(seabass::pathFromUtf8(path), "the older one", Mtime);
        return true;
    };
    std::string failure;
    std::function<MayReplace()> stillSame;
    const PutBackPrepared prepared = settleForPutBack(putBack, failure, stillSame);
    whoHasOpenForTesting() = nullptr;
    readStopsAtForTesting() = nullptr;
    const std::string what = kind.name + (hot ? ", a hot -journal" : "") + ", shared by another program that writes it and lets go"
                             + (readFails == ReadFails::WhileHeld      ? ", its read failing meanwhile"
                                : readFails == ReadFails::AfterTheLook ? ", its read failing after the first look"
                                                                       : "")
                             + ": ";
    expect(asked > 6, what + "it was asked " + std::to_string(asked) + " times, and let go");
    expect(prepared == PutBackPrepared::Failed, what + "not put back: " + failure);
    expect(readFile(db) == theirs, what + "the database is theirs");
    expect(fs::exists(log) && readFile(log) == logBefore && !logBefore.empty(), what + "the log stays where it is, as it was");
    expect(!fs::exists(fs::path(log).concat(SetAsideSuffix)), what + "nothing is set aside");
}

}  // namespace

int main()
{
    const Kind kinds[] = {{"m.db", fs::path("Engine Library") / "Database2" / "m.db", false},
                          {"exportLibrary.db", fs::path("PIONEER") / "rekordbox" / "exportLibrary.db", true}};
    emptiedJournalHeldForAMoment(kinds[0]);
    for (const ReadFails readFails : {ReadFails::Never, ReadFails::WhileHeld, ReadFails::AfterTheLook}) {
        sharedHolderKeepsItsLog(kinds[0], readFails);
    }
    sharedHolderKeepsItsLog(kinds[0], ReadFails::Never, "-journal");
    for (const Kind &kind : kinds) {
        settledOnlyWithAYes(kind);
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
        for (const bool withLog : {false, true}) {
            const std::string own = withLog ? ", the backup has a log" : "";
            stoppedRestoreThenBackUp(kind, Stick::MovedOn, withLog, "a -wal" + own);
            stoppedRestoreThenBackUp(kind, Stick::HotJournal, withLog, "a hot -journal" + own);
        }
        stoppedRestoreThenANewLog(kind);
        logCannotBeWritten(kind, false);
        logCannotBeWritten(kind, true);
        secondRestoreStopsOrFails(kind, false);
        secondRestoreStopsOrFails(kind, true);
        anotherBackupLeavesTheMark(kind);
        onlyTheLogInTheBackup(kind);
        besideAnEqualDatabase(kind);
        carryOnWithANewLog(kind);
        incompleteBackup(kind);
        incompleteBackupOverTheOldDamage(kind);
        heldBackLogWritesNothing(kind);
        driveDoesNotConfirm(kind, Stick::MovedOn);
        driveDoesNotConfirm(kind, Stick::HotJournal);
        cancelledInTheSet(kind);
    }
    if (failures > 0) {
        std::cout << failures << " failed\n";
        return 1;
    }
    std::cout << "restore_over_old_log_test: ok\n";
    return 0;
}
