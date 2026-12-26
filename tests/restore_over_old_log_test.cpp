// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Restoring a backup whose database has no -wal or -journal onto a stick
// that has one beside that database. SQLite plays a log it finds beside a
// database back into it, so an old one left there undoes the restore, or
// damages what was restored. Here the log is a real one, with frames or
// pages in it, and the restored database is opened afterwards: it has to be
// whole and hold what the backup holds. Plain SQLite stands for Engine's
// m.db, SQLCipher for Device Library Plus's exportLibrary.db.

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

void restoreOver(const Kind &kind, Stick stick, bool exact, const std::string &what)
{
    const fs::path root = seabass::testing::scratchRoot() / "seabass_restore_over_old_log";
    fs::remove_all(root);
    const fs::path source = root / "source";
    const fs::path target = root / "target";
    const fs::path work = root / "work" / "work.db";
    const std::int64_t mtime = 1'700'000'000;
    fs::create_directories((source / kind.relative).parent_path());
    fs::create_directories((target / kind.relative).parent_path());
    fs::create_directories(work.parent_path());
    writeFile(source / "Contents" / "a.mp3", pseudoRandom(9'000, 1), mtime);
    {
        const auto db = kind.open(source / kind.relative);
        if (stick == Stick::OnlyTheLogIsNewer) {
            db->query("PRAGMA journal_mode = WAL;");
        }
        fill(*db, "backed up", 300);
    }
    fs::last_write_time(source / kind.relative, seabass::infrastructure::stick_backup::fromUnixSeconds(mtime));
    assert(!fs::exists((source / kind.relative).concat("-wal")) && !fs::exists((source / kind.relative).concat("-journal")));
    const std::vector<std::string> backedUp = contentOf(kind, source / kind.relative, root / "look");
    assert(backedUp.size() == 300);

    BackupStickOptions backup;
    backup.stickRoot = source;
    backup.archivePath = root / "Seabass Backups" / "STICK.zip";
    backup.stickIdentifier = "uuid";
    backup.stickLabel = "STICK";
    assert(BackupStick::execute(backup).status == BackupOutcomeStatus::Complete);

    // The stick's own database, copied while it is open, as after a pull.
    if (stick != Stick::AnotherLibrary) {
        fs::copy_file(source / kind.relative, work);
    }
    {
        const auto db = kind.open(work);
        if (stick == Stick::HotJournal) {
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
        const std::string log = stick == Stick::HotJournal ? "-journal" : "-wal";
        for (const std::string &suffix : {std::string(), log}) {
            fs::copy_file(fs::path(work).concat(suffix), (target / kind.relative).concat(suffix));
        }
        assert(fs::file_size((target / kind.relative).concat(log)) > 4096);
        if (stick == Stick::HotJournal) {
            db->exec("ROLLBACK;");
        }
    }
    fs::last_write_time(target / kind.relative,
                        seabass::infrastructure::stick_backup::fromUnixSeconds(
                            stick == Stick::OnlyTheLogIsNewer ? mtime : mtime + 86'400));
    if (stick == Stick::OnlyTheLogIsNewer) {
        assert(readFile(target / kind.relative) == readFile(source / kind.relative));
    }
    // The log is a live one: with it, the stick's database reads otherwise.
    const std::vector<std::string> before = contentOf(kind, target / kind.relative, root / "look");
    assert(before.size() > 100 && before != backedUp);

    RestoreOptions restore;
    restore.archivePath = backup.archivePath;
    restore.targetRoot = target;
    restore.exact = exact;
    const RestoreSummary summary = RestoreStickBackup::execute(restore);
    const std::vector<std::string> after = contentOf(kind, target / kind.relative, root / "look");
    const bool right = after == backedUp;
    const bool damaged = after.size() == 1 && after.front().rfind("DAMAGED", 0) == 0;
    const std::string label = kind.name + ", " + what + (exact ? ", exact" : "") + ": ";
    std::cout << label << (right ? "the backup's content" : summaryOf(after))
              << (right ? "" : after == before ? " (what the stick had before)" : damaged ? "" : " (a mixture)")
              << ", restore said "
              << (summary.status == RestoreSummary::Status::Restored ? "Restored" : "something else") << "\n";
    expect(right, label + "the restored database is whole and holds the backup's content");
    std::error_code ec;
    fs::remove_all(root, ec);
}

}  // namespace

int main()
{
    const Kind kinds[] = {{"m.db", fs::path("Engine Library") / "Database2" / "m.db", false},
                          {"exportLibrary.db", fs::path("PIONEER") / "rekordbox" / "exportLibrary.db", true}};
    for (const Kind &kind : kinds) {
        for (const bool exact : {false, true}) {
            restoreOver(kind, Stick::OnlyTheLogIsNewer, exact, "only the -wal is newer");
            restoreOver(kind, Stick::MovedOn, exact, "the stick moved on, with a -wal");
            restoreOver(kind, Stick::OneMoreChange, exact, "the stick moved on, with one change in the -wal");
            restoreOver(kind, Stick::AnotherLibrary, exact, "another library, with a -wal");
            restoreOver(kind, Stick::HotJournal, exact, "a hot -journal");
        }
    }
    if (failures > 0) {
        std::cout << failures << " failed\n";
        return 1;
    }
    std::cout << "restore_over_old_log_test: ok\n";
    return 0;
}
