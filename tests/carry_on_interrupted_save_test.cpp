// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A save cut off by a pulled stick, then Save pressed again (#232 S5).
//
// The pull stops the save in the middle of its writes, and the rollback
// cannot run either: the stick is gone. What was written stays written,
// the changes stay staged, and the save's backups and its note stay on the
// stick. Saving the staged changes on top of that half-write would apply
// them twice where they had already landed, and the three formats would
// disagree. So once the stick is back, Save first puts back what the
// interrupted save wrote, from its backups, checks the stick, and only
// then saves the changes again.
//
// Driven through the real session over a scratch stick. One change writes
// a line to three stand-ins, one per format; the pull is a write error
// (EIO) from the second stand-in on, for the change and for its rollback.
//
// - case 1: pulled, back, plain Save: each stand-in carries the line once.
// - case 2: back, but the restore fails too: nothing more is written, the
//   change stays staged and the interrupted save is still offered.
// - case 3: back, the restore runs, the check finds a damaged m.db: the
//   change is not saved again and stays staged; the stand-ins are as they
//   were before the first save.
// - case 4: a second Save while the first is running is not a second save.
// - case 5: a save nobody asked about (no Carry On pressed, a background
//   save) is refused and writes nothing.
// - case 6: the stick changed since: a file the cut-off save wrote is
//   different. Refused, the file named, nothing written; Discard then
//   leaves nothing to carry on with.
// - case 7: the note now names another save: refused, nothing written. It
//   was so before #602 as well, and has to stay so: no proof of #602.
//   Case 7b: it names ours and an undo's copy besides: the files decide.
// - case 8: the note is gone, empty, garbage or older (#602): with the files
//   as the cut-off save left them it carries on; with one changed, or that
//   save undone elsewhere, it writes nothing and keeps the backups.
//   Case 8a: so it does over a file the save has no stamp of. Case 8c: an undo
//   that goes back whole leaves the note it wrote anew.
// - case 9: a save in two halves cut off in its second: only the second
//   half is put back, the first stays saved, and Undo Last Save takes
//   back both. Once with room on the stick and once with the stick short
//   of room, where every save frees room by deleting older automatic
//   backups: the first half's backup is not one of them. Both measured
//   as set here, whatever the disk the test runs on has free.
// - case 10: byte for byte: every file the cut-off save touched, in each
//   format's folder, is as before it, and the files it made are gone.
// - case 11: Cancel during the check ends at once.
// - case 12: a check that does not answer in time ends the save.
// - case 13: Save All from the quit dialog: refused unless asked, carried
//   on when the dialog said so.
// - case 18: Undo Last Save restores the very records its save made: one
//   gone refuses with nothing restored; one whose name another record
//   took since refuses too; a record name is never made twice by one
//   Seabass; a record made before 1.1 (no identity) is undone by its
//   name, as before.
// - case 14: a database file that could not be seen when the save ended is
//   named as one Seabass cannot tell about; one it saw is not.
// - case 17: a restore cut off as well, after a save that spelled its files
//   another way than the restore does: what the restore wrote is not taken
//   for something else's change.
// - case 20: the stick pulled as Carry On compares: said as that, nothing
//   written, and Carry On works once it is back.
// - case 21: the same with only the backups folder not there.
// - case 22: the same with the pull after the note was read: not "something
//   else changed a file".
// - cases 23, 24: the note gives a read error, or a folder is in its place:
//   nothing written, and carried on once that is over.
// - cases 29f to 29j: Undo Last Save pulled before it moved a renamed song
//   back: not asked while the song is as that save left it, asked once it
//   is not, and no file is written over (#442).
// - case 32: a plain save after a cut-off one nothing was put back for (its
//   changes discarded, or found after a restart): refused over a damaged
//   database, saved as before over a whole one (#418).
// - case 35: Undo Last Save after a cut-off save, over a file that does not
//   read: asked about when the rest of the stick reads, refused with nothing
//   written when it does not (#428). With times as FAT keeps them it waits
//   before it asks (35l to 35q, #517).
// - case 36: an undo on a stick short of room, pulled between the records it
//   releases: no Undo Last Save is offered that could only refuse (#428).
// - case 39: everything was written, but the stick did not take the last
//   flush: the undo and its note stay, after a save, an undo and Carry On's
//   put-back (#542).
// - case 40: the stick pulled after everything was written, before the last
//   step: said, and the undo goes by the files, as after a cut-off (#619).

#include <sqlite3.h>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QMetaObject>
#include <QSignalSpy>
#include <QString>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_events.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/unreadable_for_testing.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/track_import/verified_file_copy.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/undo_fingerprint.hpp"
#include "gui/edit/changes/restore_backups_change.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/local/file_library_edit_lock_store.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "folder_link.hpp"
#include "nothing_else_running.hpp"
#include "progress_wait.hpp"
#include "pulled_stick.hpp"
#include "read_stops.hpp"
#include "scratch_path.hpp"
#include "unlookable.hpp"

using namespace seabass;
using namespace seabass::gui;
using seabass::tests::holdUntil;
using seabass::tests::waitUntil;
namespace fs = std::filesystem;

namespace
{

// A pull is checked on the thread of the save it cuts off.
std::atomic<int> failures{0};

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cerr << "FAILED: " << what << "\n";
    }
}

// `folder` (a stick's, or one on it, made pullable first) goes as a
// pulled stick does, and comes back.
fs::path awayOf(const fs::path &folder)
{
    fs::path away = folder;
    away += ".away";
    return away;
}
void sayWhichDisk(const fs::path &stick)
{
    const std::string why = seabass::testing::sayWhichDisk(stick);
    check(why.empty(), why);
}
// With SEABASS_TEST_STICKS_IN (pulled_stick.hpp) every case has its whole
// stick on the other disk, pulled or not. Only cases 10, 14, 18j and 21
// have just the folder they pull there, and the rest of the stick with the
// scratch folder.
void makePullable(const fs::path &folder)
{
    const std::string why = seabass::testing::makePullable(folder);
    check(why.empty(), why);
    sayWhichDisk(folder);
}
void pull(const fs::path &folder)
{
    const std::string why = seabass::testing::pullStick(folder, awayOf(folder));
    check(why.empty(), why);
}
void putBack(const fs::path &folder)
{
    const std::string why = seabass::testing::putStickBack(awayOf(folder), folder);
    check(why.empty(), why);
}

std::string read(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

void write(const fs::path &file, const std::string &bytes)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
}

const std::string Before = "before\n";
const std::string Line = "the change\n";

// While set, every durable write fails as on a stick that is gone.
std::atomic<bool> pulled{false};
// Asked at each durable step: true pulls the stick there (case 17).
std::function<bool()> pullWhen;
// What else the pull does, as the stick goes (case 14).
std::function<void()> onPull;

// Appends a line to each stand-in in turn; the pull comes after the
// first has landed. Files it creates come first, and are gone again
// after a restore.
class LineChange : public PendingChange
{
public:
    LineChange(std::vector<std::string> files, bool pullAfterFirst, std::string line = Line,
               QString id = QStringLiteral("test:line"), bool reshapesTree = false,
               std::vector<std::string> creates = {})
        : m_files(std::move(files)), m_pullAfterFirst(pullAfterFirst), m_line(std::move(line)), m_id(std::move(id)),
          m_reshapesTree(reshapesTree), m_creates(std::move(creates))
    {
    }
    QString id() const override { return m_id; }
    QString description() const override { return QStringLiteral("write the line"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    bool reshapesPlaylistTree() const override { return m_reshapesTree; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override
    {
        std::vector<BackupTarget> targets;
        for (const auto &file : m_creates) {
            targets.push_back({file, "carry-on-test", true});
        }
        for (const auto &file : m_files) {
            targets.push_back({file, "carry-on-test"});
        }
        return targets;
    }
    ChangeOutcome apply(SaveContext &) override
    {
        for (const auto &file : m_creates) {
            std::error_code ec;
            fs::create_directories(pathFromUtf8(file).parent_path(), ec);
            if (!infrastructure::writeFileDurablyAtomic(file, "made by the save\n")) {
                return ChangeOutcome::failure(QStringLiteral("could not make ") + QString::fromStdString(file));
            }
        }
        bool first = true;
        for (const auto &file : m_files) {
            if (!first && m_pullAfterFirst) {
                // Once: saved again, the same change runs on a stick that is there.
                pulled = true;
                m_pullAfterFirst = false;
                if (onPull) {
                    onPull();
                }
            }
            first = false;
            if (!infrastructure::writeFileDurablyAtomic(file, read(pathFromUtf8(file)) + m_line)) {
                return ChangeOutcome::failure(QStringLiteral("could not write ") + QString::fromStdString(file));
            }
        }
        return ChangeOutcome::success();
    }

private:
    std::vector<std::string> m_files;
    bool m_pullAfterFirst;
    std::string m_line;
    QString m_id;
    bool m_reshapesTree;
    std::vector<std::string> m_creates;
};

// The same, and says when the save asks which files it will write: right
// before it looks at each of them, and after Carry On's own check.
class LineChangeSayingWhenAsked : public LineChange
{
public:
    LineChangeSayingWhenAsked(std::vector<std::string> files, std::string line, QString id, std::function<void()> asked)
        : LineChange(std::move(files), false, std::move(line), std::move(id)), m_asked(std::move(asked))
    {
    }
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override
    {
        m_asked();
        return LineChange::filesToBackup(ctx);
    }

private:
    std::function<void()> m_asked;
};

// A LineChange whose look at the stick before the save (beforeSave())
// throws: an error, or the cancel a read stopped by Cancel throws (case 38).
class LookThrowsChange : public LineChange
{
public:
    LookThrowsChange(std::vector<std::string> files, bool cancel)
        : LineChange(std::move(files), false, Line, QStringLiteral("test:look-throws")), m_cancel(cancel)
    {
    }
    bool looksAtStickBeforeSave() const override { return true; }
    void beforeSave(SaveContext &) override
    {
        if (m_cancel) {
            throw application::OperationCancelled();
        }
        throw std::runtime_error("the look at the stick failed on purpose");
    }

private:
    bool m_cancel;
};

// SQL run on a real database in rollback mode, as a player or Engine
// writes one: in place, the file's first page counting the commit.
bool runSql(const fs::path &db, const std::string &sql)
{
    sqlite3 *handle = nullptr;
    char *message = nullptr;
    bool ok = sqlite3_open(pathToUtf8(db).c_str(), &handle) == SQLITE_OK
              && sqlite3_exec(handle, sql.c_str(), nullptr, nullptr, &message) == SQLITE_OK;
    if (!ok) {
        std::cerr << "sql on " << pathToUtf8(db) << ": " << (message ? message : sqlite3_errmsg(handle)) << "\n";
    }
    sqlite3_free(message);
    sqlite3_close(handle);
    return ok;
}

// SQL run on a database in WAL mode by a writer the stick took away before
// it checkpointed: the commit stays in the -wal beside it (case 30).
bool runSqlLeavingWal(const fs::path &db, const std::string &sql)
{
    sqlite3 *handle = nullptr;
    char *message = nullptr;
    bool ok = sqlite3_open(pathToUtf8(db).c_str(), &handle) == SQLITE_OK
              && sqlite3_db_config(handle, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, nullptr) == SQLITE_OK
              && sqlite3_exec(handle, "PRAGMA wal_autocheckpoint=0;", nullptr, nullptr, &message) == SQLITE_OK
              && sqlite3_exec(handle, sql.c_str(), nullptr, nullptr, &message) == SQLITE_OK;
    if (!ok) {
        std::cerr << "sql on " << pathToUtf8(db) << ": " << (message ? message : sqlite3_errmsg(handle)) << "\n";
    }
    sqlite3_free(message);
    sqlite3_close(handle);
    return ok;
}

// A row its index does not name, as a torn rollback leaves one: the full
// integrity_check finds it, the quick one does not (case 32).
bool addRowPastItsIndex(const fs::path &db)
{
    for (const char *sql : {"PRAGMA writable_schema=ON; UPDATE sqlite_master SET sql='CREATE INDEX t_x ON t(x) WHERE 0' "
                            "WHERE name='t_x'",
                            "INSERT INTO t VALUES ('past the index')",
                            "PRAGMA writable_schema=ON; UPDATE sqlite_master SET sql='CREATE INDEX t_x ON t(x)' "
                            "WHERE name='t_x'"}) {
        sqlite3 *handle = nullptr;
        const bool ok = sqlite3_open(pathToUtf8(db).c_str(), &handle) == SQLITE_OK
                        && sqlite3_db_config(handle, SQLITE_DBCONFIG_DEFENSIVE, 0, nullptr) == SQLITE_OK
                        && sqlite3_exec(handle, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
        if (!ok) {
            std::cerr << "past the index: " << sqlite3_errmsg(handle) << "\n";
        }
        sqlite3_close(handle);
        if (!ok) {
            return false;
        }
    }
    return true;
}

// The rows of table t, in order, read as SQLite reads them (a -wal beside
// the file replayed): "" when it cannot be read.
std::string rowsOf(const fs::path &db)
{
    sqlite3 *handle = nullptr;
    std::string rows;
    if (sqlite3_open_v2(pathToUtf8(db).c_str(), &handle, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
        sqlite3_stmt *statement = nullptr;
        if (sqlite3_prepare_v2(handle, "SELECT x FROM t ORDER BY rowid", -1, &statement, nullptr) == SQLITE_OK) {
            while (sqlite3_step(statement) == SQLITE_ROW) {
                rows += reinterpret_cast<const char *>(sqlite3_column_text(statement, 0));
                rows += ' ';
            }
        }
        sqlite3_finalize(statement);
    }
    sqlite3_close(handle);
    return rows;
}

// A save that adds a row to a database in WAL mode and is cut off before
// the row is checkpointed: the stick goes, the -wal holds it (case 30).
class WalChange : public PendingChange
{
public:
    WalChange(fs::path root, fs::path db, std::vector<std::string> standIns)
        : m_root(std::move(root)), m_db(std::move(db)), m_standIns(std::move(standIns))
    {
    }
    QString id() const override { return QStringLiteral("test:wal"); }
    QString description() const override { return QStringLiteral("add a row"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override
    {
        const std::string db = pathToUtf8(m_db);
        std::vector<BackupTarget> targets{{db, "carry-on-test"},
                                          {db + "-wal", "carry-on-test", true},
                                          {db + "-journal", "carry-on-test", true}};
        for (const auto &file : m_standIns) {
            targets.push_back({file, "carry-on-test"});
        }
        return targets;
    }
    ChangeOutcome apply(SaveContext &) override
    {
        if (!runSqlLeavingWal(m_db, "INSERT INTO t VALUES ('cut')")) {
            return ChangeOutcome::failure(QStringLiteral("could not write the database"));
        }
        // The stick goes, its folder with it: nothing of the save's
        // rollback reaches it.
        pull(m_root);
        pulled = true;
        for (const auto &file : m_standIns) {
            if (!infrastructure::writeFileDurablyAtomic(file, read(pathFromUtf8(file)) + Line)) {
                return ChangeOutcome::failure(QStringLiteral("could not write ") + QString::fromStdString(file));
            }
        }
        return ChangeOutcome::success();
    }

private:
    fs::path m_root;
    fs::path m_db;
    std::vector<std::string> m_standIns;
};

// A save whose row stays in the -wal of a database in WAL mode; with
// `fail` it folds the log and leaves another, then fails (case 33).
class LogRowChange : public PendingChange
{
public:
    LogRowChange(fs::path db, std::string row, bool fail) : m_db(std::move(db)), m_row(std::move(row)), m_fail(fail) {}
    QString id() const override { return QStringLiteral("test:log-row:") + QString::fromStdString(m_row); }
    QString description() const override { return QStringLiteral("add a row"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override
    {
        const std::string db = pathToUtf8(m_db);
        return {{db, "carry-on-test"}, {db + "-wal", "carry-on-test", true}, {db + "-journal", "carry-on-test", true}};
    }
    ChangeOutcome apply(SaveContext &) override
    {
        const std::string insert = "INSERT INTO t VALUES ('" + m_row + "')";
        // Folded, so the database itself is one of the files to put back.
        if ((m_fail && !runSql(m_db, insert + "; PRAGMA wal_checkpoint(TRUNCATE)")) || !runSqlLeavingWal(m_db, insert)) {
            return ChangeOutcome::failure(QStringLiteral("could not write the database"));
        }
        return m_fail ? ChangeOutcome::failure(QStringLiteral("the second save failed on purpose")) : ChangeOutcome::success();
    }

private:
    fs::path m_db;
    std::string m_row;
    bool m_fail;
};

// A save that writes a database in place (#413): one row added, then,
// with `fail`, the change fails and the save goes back whole.
class DatabaseChange : public PendingChange
{
public:
    DatabaseChange(fs::path db, std::string row, bool fail) : m_db(std::move(db)), m_row(std::move(row)), m_fail(fail) {}
    QString id() const override { return QStringLiteral("test:database:") + QString::fromStdString(m_row); }
    QString description() const override { return QStringLiteral("add a row"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override
    {
        const std::string db = pathToUtf8(m_db);
        return {{db, "carry-on-test"}, {db + "-journal", "carry-on-test", true}};
    }
    // The database's bytes as they were under a new time, as a transaction
    // of its own that went back leaves it; then the change fails.
    bool touchOnly = false;
    ChangeOutcome apply(SaveContext &) override
    {
        if (touchOnly) {
            fs::last_write_time(m_db, fs::file_time_type::clock::now());
            return ChangeOutcome::failure(QStringLiteral("the second save failed on purpose"));
        }
        if (!runSql(m_db, "INSERT INTO t VALUES ('" + m_row + "')")) {
            return ChangeOutcome::failure(QStringLiteral("could not write the database"));
        }
        if (m_fail) {
            return ChangeOutcome::failure(QStringLiteral("the second save failed on purpose"));
        }
        return ChangeOutcome::success();
    }

private:
    fs::path m_db;
    std::string m_row;
    bool m_fail;
};

// A save that moves a file to another name, noted so its undo moves it
// back, and adds a line to each stand-in (case 29e).
class MoveChange : public PendingChange
{
public:
    MoveChange(fs::path from, fs::path to, std::vector<std::string> standIns)
        : m_from(std::move(from)), m_to(std::move(to)), m_standIns(std::move(standIns))
    {
    }
    QString id() const override { return QStringLiteral("test:move"); }
    QString description() const override { return QStringLiteral("move"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override
    {
        std::vector<BackupTarget> targets;
        for (const auto &file : m_standIns) {
            targets.push_back({file, "carry-on-test"});
        }
        return targets;
    }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        // A record of its own, newer than the stand-ins': the undo moves
        // the song back first.
        ctx.noteMoved(pathToUtf8(m_from), pathToUtf8(m_to), "carry-on-test-move");
        std::error_code ec;
        fs::rename(m_from, m_to, ec);
        if (ec) {
            return ChangeOutcome::failure(QStringLiteral("could not move"));
        }
        for (const auto &file : m_standIns) {
            if (!infrastructure::writeFileDurablyAtomic(file, read(pathFromUtf8(file)) + Line)) {
                return ChangeOutcome::failure(QStringLiteral("could not write ") + QString::fromStdString(file));
            }
        }
        return ChangeOutcome::success();
    }

private:
    fs::path m_from;
    fs::path m_to;
    std::vector<std::string> m_standIns;
};

// Whether a stick may have rounded the file's time: two writes may share it.
bool roundedTime(const fs::path &file)
{
    return fs::last_write_time(file).time_since_epoch() % std::chrono::milliseconds(10) == fs::file_time_type::duration::zero();
}

// While it lives, the clock that says whether a file's time may hide a
// write (timeMayHideAWrite()) stands still: how much is read then depends
// on the disk alone, not on how fast the test runs.
class StoppedClock
{
public:
    explicit StoppedClock(fs::file_time_type at) { infrastructure::fileTimeHooksForTesting().clock = [at] { return at; }; }
    ~StoppedClock() { infrastructure::fileTimeHooksForTesting().clock = nullptr; }
    StoppedClock(const StoppedClock &) = delete;
    StoppedClock &operator=(const StoppedClock &) = delete;
};

// While it lives, files have the times a stick with steps of two seconds
// gives them, `ahead` of the clock: a stick's local time after a change of
// zone (case 35l).
class SteppedTimes
{
public:
    explicit SteppedTimes(std::chrono::seconds ahead)
    {
        using Time = fs::file_time_type;
        infrastructure::fileTimeHooksForTesting() = {
            [ahead](const fs::path &, Time real) {
                return Time(real.time_since_epoch() - real.time_since_epoch() % std::chrono::seconds(2)) + ahead;
            },
            [by = m_clockAhead] { return Time::clock::now() + std::chrono::seconds(by->load()); }};
    }
    ~SteppedTimes() { infrastructure::fileTimeHooksForTesting() = {}; }
    void clockGoesAhead(std::chrono::seconds by) const { m_clockAhead->store(by.count()); }
    SteppedTimes(const SteppedTimes &) = delete;
    SteppedTimes &operator=(const SteppedTimes &) = delete;

private:
    std::shared_ptr<std::atomic<long long>> m_clockAhead = std::make_shared<std::atomic<long long>>(0);
};

// A save that rewrites a file, then fails and goes back whole (case 27c).
class RewriteAndFailChange : public PendingChange
{
public:
    explicit RewriteAndFailChange(fs::path file) : m_file(std::move(file)) {}
    QString id() const override { return QStringLiteral("test:rewrite-and-fail"); }
    QString description() const override { return QStringLiteral("rewrite"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override { return {{pathToUtf8(m_file), "carry-on-test"}}; }
    ChangeOutcome apply(SaveContext &) override
    {
        if (!infrastructure::writeFileDurablyAtomic(pathToUtf8(m_file), "rewritten by the failed save")) {
            return ChangeOutcome::failure(QStringLiteral("could not write"));
        }
        return ChangeOutcome::failure(QStringLiteral("the second save failed on purpose"));
    }

private:
    fs::path m_file;
};

// One half of a click (case 28): a row added to a database in place,
// then a line to each text file. With `pullAfterRow` the stick goes after
// the row, once; run again (Carry On), the row is added again only with
// `rowAgain`.
class HalfChange : public PendingChange
{
public:
    HalfChange(QString id, bool secondHalf, fs::path db, std::vector<std::string> texts, bool pullAfterRow, bool rowAgain)
        : m_id(std::move(id)), m_secondHalf(secondHalf), m_db(std::move(db)), m_texts(std::move(texts)),
          m_pullAfterRow(pullAfterRow), m_rowAgain(rowAgain)
    {
    }
    QString id() const override { return m_id; }
    QString description() const override { return QStringLiteral("a half"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    bool reshapesPlaylistTree() const override { return m_secondHalf; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override
    {
        const std::string db = pathToUtf8(m_db);
        std::vector<BackupTarget> targets{{db, "carry-on-test"}, {db + "-journal", "carry-on-test", true}};
        for (const auto &file : m_texts) {
            targets.push_back({file, "carry-on-test"});
        }
        return targets;
    }
    ChangeOutcome apply(SaveContext &) override
    {
        if ((m_runs++ == 0 || m_rowAgain) && !runSql(m_db, "INSERT INTO t VALUES ('" + m_id.toStdString() + "')")) {
            return ChangeOutcome::failure(QStringLiteral("could not write the database"));
        }
        if (m_pullAfterRow) {
            m_pullAfterRow = false;
            pulled = true;
        }
        for (const auto &file : m_texts) {
            if (!infrastructure::writeFileDurablyAtomic(file, read(pathFromUtf8(file)) + Line)) {
                return ChangeOutcome::failure(QStringLiteral("could not write ") + QString::fromStdString(file));
            }
        }
        return ChangeOutcome::success();
    }

private:
    QString m_id;
    bool m_secondHalf;
    fs::path m_db;
    std::vector<std::string> m_texts;
    bool m_pullAfterRow;
    bool m_rowAgain;
    int m_runs = 0;
};

// A save of another stick that copies tracks with their analysis from
// `library` (an export, #371), held in its apply() until readGo.
std::atomic<bool> readEntered{false};
std::atomic<bool> readGo{false};
class ReadsLibraryChange : public PendingChange
{
public:
    explicit ReadsLibraryChange(QString library) : m_library(std::move(library)) {}
    QString id() const override { return QStringLiteral("test:reads-library"); }
    QString description() const override { return QStringLiteral("copy with its analysis"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    QStringList libraryReadPaths() const override { return {m_library}; }
    ChangeOutcome apply(SaveContext &) override
    {
        readEntered = true;
        holdUntil("the save that reads another stick's library", [] { return readGo.load(); });
        return ChangeOutcome::success();
    }

private:
    QString m_library;
};

// A save as an import of many tracks with their analysis makes it (case
// 27): each audio file copied as the import copies it (copyFileVerified,
// and its hashes told to the save), each analysis file written durably,
// all of them new, and a line added to each stand-in.
class BulkChange : public PendingChange
{
public:
    BulkChange(std::vector<std::pair<fs::path, fs::path>> audio, std::vector<fs::path> analysis, std::string analysisBytes,
               std::vector<std::string> standIns, std::vector<std::string> alsoBackedUp = {})
        : m_audio(std::move(audio)), m_analysis(std::move(analysis)), m_analysisBytes(std::move(analysisBytes)),
          m_standIns(std::move(standIns)), m_alsoBackedUp(std::move(alsoBackedUp))
    {
    }
    QString id() const override { return QStringLiteral("test:bulk"); }
    QString description() const override { return QStringLiteral("import many tracks"); }
    QString unit() const override { return QStringLiteral("things"); }
    QStringList formatsTouched() const override { return {}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override
    {
        std::vector<BackupTarget> targets;
        for (const auto &[source, destination] : m_audio) {
            targets.push_back({pathToUtf8(destination), "carry-on-test", true});
        }
        for (const auto &file : m_analysis) {
            targets.push_back({pathToUtf8(file), "carry-on-test", true});
        }
        for (const auto &file : m_standIns) {
            targets.push_back({file, "carry-on-test"});
        }
        for (const auto &file : m_alsoBackedUp) {
            targets.push_back({file, "carry-on-test"});
        }
        return targets;
    }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        bool ahead = false;
        for (const auto &[source, destination] : m_audio) {
            fs::create_directories(destination.parent_path());
            // Every other song as a copy made ahead makes it: to the waiting
            // name, then moved to its own.
            ahead = !ahead;
            fs::path to = destination;
            if (ahead) {
                to += infrastructure::track_import::ImportVerifiedSuffix;
            }
            const auto copied = infrastructure::track_import::copyFileVerified(source, to, {});
            if (!copied.copied) {
                return ChangeOutcome::failure(QString::fromStdString(copied.error));
            }
            if (ahead) {
                std::error_code ec;
                fs::rename(to, destination, ec);
                if (ec) {
                    return ChangeOutcome::failure(QStringLiteral("could not move a song copied ahead"));
                }
            }
            ctx.noteWrittenFile(pathToUtf8(destination), infrastructure::hashing::toHex(copied.sha256), copied.endsSha256);
        }
        for (const auto &file : m_analysis) {
            fs::create_directories(file.parent_path());
            if (!infrastructure::writeFileDurablyAtomic(pathToUtf8(file), m_analysisBytes + pathToUtf8(file))) {
                return ChangeOutcome::failure(QStringLiteral("could not write an analysis file"));
            }
        }
        for (const auto &file : m_standIns) {
            if (!infrastructure::writeFileDurablyAtomic(file, read(pathFromUtf8(file)) + Line)) {
                return ChangeOutcome::failure(QStringLiteral("could not write a stand-in"));
            }
        }
        return ChangeOutcome::success();
    }

private:
    std::vector<std::pair<fs::path, fs::path>> m_audio;
    std::vector<fs::path> m_analysis;
    std::string m_analysisBytes;
    std::vector<std::string> m_standIns;
    std::vector<std::string> m_alsoBackedUp;  // and left as they are
};

// Whether a case takes the stick's folder away (pull()), or only a folder
// on it, which it makes pullable itself.
enum class Pullable { No, Yes, OneFolder };

struct Stick
{
    fs::path root;
    fs::path pioneer;
    fs::path engine;
    std::vector<fs::path> standIns;

    explicit Stick(const fs::path &where, Pullable pullable = Pullable::No)
        : root(where), pioneer(where / "PIONEER"), engine(where / "Engine Library")
    {
        fs::remove_all(root);
        if (pullable == Pullable::Yes || (pullable == Pullable::No && seabass::testing::sticksGoElsewhere())) {
            makePullable(root);
        } else if (pullable == Pullable::No) {
            fs::create_directories(root);
            sayWhichDisk(root);
        }
        standIns = {pioneer / "rekordbox" / "stand-in-pdb", pioneer / "rekordbox" / "stand-in-onelibrary",
                    engine / "Database2" / "stand-in-engine"};
        for (const auto &file : standIns) {
            write(file, Before);
        }
    }
    std::vector<std::string> files() const
    {
        std::vector<std::string> out;
        for (const auto &file : standIns) {
            out.push_back(pathToUtf8(file));
        }
        return out;
    }
    // How many times each stand-in carries the line.
    std::vector<int> lines(const std::string &line = Line) const
    {
        std::vector<int> out;
        for (const auto &file : standIns) {
            const std::string text = read(file);
            int count = 0;
            for (std::size_t at = text.find(line); at != std::string::npos; at = text.find(line, at + 1)) {
                ++count;
            }
            out.push_back(count);
        }
        return out;
    }
    bool asBefore() const
    {
        for (const auto &file : standIns) {
            if (read(file) != Before) {
                return false;
            }
        }
        return true;
    }
};

// Copies from another stick, which is not there any more once Carry On
// has put this one back.
class CopiesFromChange : public LineChange
{
public:
    explicit CopiesFromChange(const Stick &stick) : LineChange(stick.files(), true), m_stick(stick) {}
    SourceStick sourceStick() const override
    {
        const bool putBack = pulledOnce && m_stick.lines() == std::vector<int>{0, 0, 0};
        return putBack ? SourceStick{QStringLiteral("/the other one"), QStringLiteral("uuid-other")} : SourceStick{};
    }
    static inline bool pulledOnce = false;

private:
    const Stick &m_stick;
};

std::string said(const std::vector<int> &counts)
{
    std::string out;
    for (int count : counts) {
        out += std::to_string(count) + " ";
    }
    return out;
}

// The wait only ends a hang: a large save alone takes most of a minute on
// a slow machine (case 27).
QVariantMap finishOne(QSignalSpy &finished)
{
    if (finished.isEmpty() && !finished.wait(seabass::tests::HangLimitMs)) {
        return {{QStringLiteral("error"), QStringLiteral("(not finished)")}};
    }
    return finished.takeFirst().at(0).toMap();
}

// The same for a press that starts a save or answers at once. One that does
// neither, as Undo Last Save with nothing to undo, is not waited for: the
// case fails right away.
QVariantMap finishPressed(LibraryEditSession *session, QSignalSpy &finished)
{
    if (finished.isEmpty() && !session->writing()) {
        return {{QStringLiteral("error"), QStringLiteral("(nothing was started)")}};
    }
    return finishOne(finished);
}

// The save pulled after its first write: it ends with an error, the
// rollback could not run, and the session holds the interrupted save.
bool pullMidSave(LibraryEditSession *session, const Stick &stick)
{
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    pulled = false;
    if (!session->stage(std::make_unique<LineChange>(stick.files(), true))) {
        return false;
    }
    session->save();
    const QVariantMap summary = finishPressed(session, finished);
    session->setStickPresent(false, QStringLiteral("hardware"));
    return !summary.value("error").toString().isEmpty() && session->interruptedSave() && session->pendingCount() == 1
           && stick.lines() == std::vector<int>{1, 0, 0};
}

// Save pressed on the page: the question answered with Carry On.
QVariantMap carryOn(LibraryEditSession *session)
{
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    session->confirmCarryOn();
    session->save();
    return finishPressed(session, finished);
}

QVariantMap undo(LibraryEditSession *session)
{
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    session->undoLastSave();
    return finishPressed(session, finished);
}

// What a pull can leave of the note (#600): "gone", "empty", or "garbage".
void loseNote(LibraryEditSession *session, const std::string &how)
{
    const fs::path note = infrastructure::backup::interruptedSaveNote(session->stickBackupDir());
    check(fs::exists(note), "the note is there to be lost");
    if (how == "gone") {
        fs::remove(note);
    } else {
        write(note, how == "empty" ? std::string() : std::string(read(note).size(), '\0'));
    }
}

// Undo Last Save, the question it may ask after a cut-off run answered
// yes (#413). `asked`, if given, gets the question.
QVariantMap undoAnsweringYes(LibraryEditSession *session, QString *asked = nullptr)
{
    QVariantMap first = undo(session);
    if (asked) {
        *asked = first.value("undoQuestion").toString();
    }
    if (first.value("undoQuestion").toString().isEmpty()) {
        return first;
    }
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    session->undoLastSaveOverAsked();
    return finishPressed(session, finished);
}

// After a cut-off run nothing refuses for content: what is not proven
// Seabass's own is asked about (#413).
const QString CannotTell = QStringLiteral("Seabass can't tell whether ");
const QString PutBack = QStringLiteral("\n\nPut back: everything goes back to how it was before that save, and such changes are lost.");
const QString LosesSince = QStringLiteral(
    "\n\nPut back: everything goes back to how it was before that save, and changes made since are lost.");

// A check of the stick that waits until the test lets it go.
std::atomic<bool> checkEntered{false};
std::atomic<bool> checkReleased{false};
std::vector<std::string> slowCheck(const std::string &, const std::string &)
{
    checkEntered = true;
    // Let go by the case alone: it looks at how soon the save goes on without
    // the check's answer, and a check that came back by itself would give one.
    holdUntil("the check of the stick before Carry On", [] { return checkReleased.load(); });
    return {};
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    // One part of the cases, as ctest runs them side by side (1: cases 1 to
    // 25 and 27, 2: 26 and 28 to 39), or all of them.
    const int part = argc > 1 ? std::atoi(argv[1]) : 0;
    if (part < 0 || part > 2 || (argc > 1 && part == 0)) {
        std::cerr << "carry_on_interrupted_save_test: no part " << argv[1] << "\n";
        return 1;
    }
    // SEABASS_CARRY_ON_CASES ("8a 23", say) runs only those cases, for a red
    // check of one. `names`: the case, or those that run as one.
    const QStringList only = qEnvironmentVariable("SEABASS_CARRY_ON_CASES").split(QLatin1Char(' '), Qt::SkipEmptyParts);
    QStringList notRun = only;
    const auto runs = [part, &only, &notRun](int which, const char *names) {
        if (part != 0 && part != which) {
            return false;
        }
        bool wanted = only.isEmpty();
        for (const QString &name : QString::fromLatin1(names).split(QLatin1Char(' '))) {
            wanted = wanted || only.contains(name);
            notRun.removeAll(name);
        }
        return wanted;
    };
    const fs::path scratch = seabass::testing::scratchRoot() / "carry_on_interrupted_save_test";
    const std::string cleared = seabass::testing::removeWithSticks(scratch);
    check(cleared.empty(), cleared);
    fs::create_directories(scratch);
    // Most cases pull a stick, and where that can't be done each waits for
    // the pull until its time is up.
    if (seabass::testing::diskHoldsNoLinks(scratch)) {
        std::cerr << "FAILED: NOTHING CHECKED: no stick can be pulled on this disk, it holds no links. Run this with the "
                     "scratch folder on another disk, and SEABASS_TEST_STICKS_IN naming a folder on this one\n";
        return 1;
    }
    const bool sticksHoldNoLinks = seabass::testing::sticksGoElsewhere()
        && seabass::testing::diskHoldsNoLinks(pathFromUtf8(qEnvironmentVariable("SEABASS_TEST_STICKS_IN").toStdString()));
    seabass::testing::sandboxSeabassHome(scratch / "home");
    seabass::testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);

    EditSessionRegistry::setStickIdentityProbeForTesting(
        [](const QString &) { return EditSessionRegistry::ProbedIdentity{QStringLiteral("uuid-S5"), true}; });
    const auto pullsTheStick = [](const std::string &, infrastructure::DurableStep) {
        if (!pulled && pullWhen && pullWhen()) {
            pulled = true;
        }
        return pulled ? EIO : 0;
    };
    infrastructure::setDurableStepFailureForTests(pullsTheStick);
    EditSessionRegistry registry(std::make_unique<infrastructure::local::FileLibraryEditLockStore>(scratch / "locks"));
    const auto open = [&](const QString &id, const Stick &stick) {
        return registry.openSession(id, QStringLiteral("S5"), pathToQString(stick.pioneer), pathToQString(stick.engine));
    };

    // ---- 1. pulled, back, plain Save: the three agree ------------------------------------------------------
    if (runs(1, "1")) {
        Stick stick(scratch / "one");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-one"), stick);
        check(pullMidSave(session, stick), "case 1: the pull leaves an interrupted save (lines " + said(stick.lines()) + ")");
        pulled = false;
        session->setStickPresent(true, QStringLiteral("hardware"));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->confirmCarryOn();
        session->save();
        const QVariantMap summary = finishOne(finished);
        check(summary.value("error").toString().isEmpty(),
              "case 1: the save after the return ends well: " + summary.value("error").toString().toStdString());
        check(stick.lines() == std::vector<int>{1, 1, 1},
              "case 1: each stand-in carries the line once, not twice (lines " + said(stick.lines()) + ")");
        check(!session->interruptedSave() && session->pendingCount() == 0, "case 1: nothing interrupted, nothing staged");
        check(session->canUndo(), "case 1: and the save can be undone");
        // Undo Last Save after the carried-on save: back to before both.
        const QVariantMap undone = undo(session);
        check(undone.value("error").toString().isEmpty(),
              "case 1: Undo Last Save ends well: " + undone.value("error").toString().toStdString());
        check(stick.asBefore(), "case 1: and Undo takes the stick back to before the cut-off save (lines "
                                    + said(stick.lines()) + ")");
        std::cout << "case 1 (pulled mid-save, back, plain Save: the three formats agree) done\n";
    }

    // ---- 2. the restore fails too: nothing more is written ---------------------------------------------
    if (runs(1, "2")) {
        Stick stick(scratch / "two");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-two"), stick);
        check(pullMidSave(session, stick), "case 2: the pull leaves an interrupted save");
        session->setStickPresent(true, QStringLiteral("hardware"));
        pulled = true;  // still nothing can be written
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->confirmCarryOn();
        session->save();
        const QVariantMap summary = finishOne(finished);
        pulled = false;
        check(!summary.value("error").toString().isEmpty(), "case 2: the save says it could not finish");
        check(stick.lines() == std::vector<int>{1, 0, 0}, "case 2: nothing more is written (lines " + said(stick.lines()) + ")");
        check(session->pendingCount() == 1, "case 2: the change stays staged");
        check(session->interruptedSave() && session->canUndo(), "case 2: and the interrupted save is still offered");
        std::cout << "case 2 (the restore fails: nothing more is written, the change stays staged) done\n";
    }

    // ---- 3. the check finds a damaged m.db: the change is not saved again ------------------------------
    if (runs(1, "3")) {
        Stick stick(scratch / "three");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-three"), stick);
        check(pullMidSave(session, stick), "case 3: the pull leaves an interrupted save");
        pulled = false;
        // What a player, or the pull itself, could have left behind.
        write(stick.engine / "Database2" / "m.db", "not a database at all, only some bytes standing where it was");
        session->setStickPresent(true, QStringLiteral("hardware"));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->confirmCarryOn();
        session->save();
        const QVariantMap summary = finishOne(finished);
        const std::string error = summary.value("error").toString().toStdString();
        check(error.find("m.db") != std::string::npos, "case 3: the save says what it found: " + error);
        check(stick.asBefore(), "case 3: what the interrupted save wrote is put back, nothing new (lines "
                                    + said(stick.lines()) + ")");
        check(session->pendingCount() == 1, "case 3: the change stays staged");
        std::cout << "case 3 (the check finds a problem: the change is not saved again) done\n";
    }

    // ---- 4. a second Save while the first runs is not a second save ------------------------------------
    if (runs(1, "4")) {
        Stick stick(scratch / "four");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-four"), stick);
        check(pullMidSave(session, stick), "case 4: the pull leaves an interrupted save");
        pulled = false;
        session->setStickPresent(true, QStringLiteral("hardware"));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->confirmCarryOn();
        session->save();
        session->save();
        const QVariantMap summary = finishOne(finished);
        check(summary.value("error").toString().isEmpty(), "case 4: the save ends well");
        check(!finished.wait(2000), "case 4: one save, one summary");
        check(stick.lines() == std::vector<int>{1, 1, 1}, "case 4: the line once in each (lines " + said(stick.lines()) + ")");
        std::cout << "case 4 (a second Save while the first runs) done\n";
    }

    // ---- 5. a save nobody asked about is refused -------------------------------------------------------
    if (runs(1, "5")) {
        Stick stick(scratch / "five");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-five"), stick);
        check(pullMidSave(session, stick), "case 5: the pull leaves an interrupted save");
        pulled = false;
        session->setStickPresent(true, QStringLiteral("hardware"));
        check(session->saveFinishesInterruptedFirst(), "case 5: the next save carries on first");
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        const std::string plain = finishOne(finished).value("error").toString().toStdString();
        check(plain.find("did not finish") != std::string::npos, "case 5: a plain save is refused: " + plain);
        session->saveInBackground();
        const std::string background = finishOne(finished).value("error").toString().toStdString();
        check(background.find("did not finish") != std::string::npos,
              "case 5: a background save is refused: " + background);
        check(stick.lines() == std::vector<int>{1, 0, 0}, "case 5: nothing is written (lines " + said(stick.lines()) + ")");
        check(session->pendingCount() == 1 && session->saveFinishesInterruptedFirst(),
              "case 5: the change stays staged, Carry On still offered");
        std::cout << "case 5 (a save nobody asked about is refused) done\n";
    }

    // ---- 6. a file the cut-off save wrote changed since: refused, named --------------------------------
    if (runs(1, "6")) {
        Stick stick(scratch / "six");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-six"), stick);
        check(pullMidSave(session, stick), "case 6: the pull leaves an interrupted save");
        pulled = false;
        // What a player writing to the stick in between could leave.
        const std::string changed = read(stick.standIns[0]) + "a player wrote this\n";
        write(stick.standIns[0], changed);
        session->setStickPresent(true, QStringLiteral("hardware"));
        const std::string error = carryOn(session).value("error").toString().toStdString();
        check(error.find("something else changed the rekordbox library on the stick") != std::string::npos
                  && error.find("Engine") == std::string::npos && error.find("stand-in") == std::string::npos,
              "case 6: the save names what changed, only that, and no file name (#418): " + error);
        check(read(stick.standIns[0]) == changed && read(stick.standIns[1]) == Before && read(stick.standIns[2]) == Before,
              "case 6: nothing is written");
        check(session->pendingCount() == 1 && session->saveFinishesInterruptedFirst(),
              "case 6: the change stays staged, the cut-off save still stands");
        session->discard();
        check(session->pendingCount() == 0 && !session->saveFinishesInterruptedFirst(),
              "case 6: Discard leaves nothing to carry on with");
        std::cout << "case 6 (a file changed since: refused, named, nothing written) done\n";
    }

    // ---- 6b. a file that cannot be read, and a stick that does not answer: neither is "changed" (#418) --
    if (runs(1, "6b")) {
        Stick stick(scratch / "six-b");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-six-b"), stick);
        check(pullMidSave(session, stick), "case 6b: the pull leaves an interrupted save");
        pulled = false;
        session->setStickPresent(true, QStringLiteral("hardware"));
        // A folder where the file was cannot be read as one.
        const std::string left = read(stick.standIns[0]);
        fs::remove(stick.standIns[0]);
        fs::create_directories(stick.standIns[0]);
        const std::string unread = carryOn(session).value("error").toString().toStdString();
        check(unread.find("Seabass could not read the rekordbox library on the stick, so it cannot tell whether something "
                          "else changed it since") != std::string::npos,
              "case 6b: it could not be read: " + unread);
        check(session->pendingCount() == 1 && session->saveFinishesInterruptedFirst(), "case 6b: Carry On is still offered");
        fs::remove(stick.standIns[0]);
        write(stick.standIns[0], left);

        static std::atomic<bool> answers{false};
        answers = false;
        LibraryEditSession::setCarryOnNoteReadForTesting([] {
            seabass::tests::holdUntil("the look at the save note, until Carry On gave up on it", [] { return answers.load(); });
        });
        LibraryEditSession::setCarryOnCheckLimitForTesting(500);
        const std::string late = carryOn(session).value("error").toString().toStdString();
        answers = true;
        LibraryEditSession::setCarryOnNoteReadForTesting(nullptr);
        LibraryEditSession::setCarryOnCheckLimitForTesting(60000);
        check(late.find("because the stick did not answer in time") != std::string::npos
                  && late.find("changed") == std::string::npos,
              "case 6b: it did not answer in time: " + late);
        check(session->pendingCount() == 1 && session->saveFinishesInterruptedFirst(), "case 6b: and still offered");
        std::cout << "case 6b (not read, or not in time: said so) done\n";
    }

    // ---- 6c. its own note does not fit, and the other has gone meanwhile: said with what to do (#591) ----
    if (runs(1, "6c")) {
        Stick stick(scratch / "six-c");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-six-c"), stick);
        check(pullMidSave(session, stick), "case 6c: the pull leaves an interrupted save");
        pulled = false;
        session->setStickPresent(true, QStringLiteral("hardware"));
        const std::vector<int> before = stick.lines();
        LibraryEditSession::setCarryOnNoteReadForTesting([note = infrastructure::backup::interruptedSaveNote(session->stickBackupDir())] {
            std::error_code ec;
            fs::remove(note, ec);
        });
        infrastructure::setDurableStepFailureForTests([](const std::string &path, infrastructure::DurableStep) {
            return path.find(".save-in-progress") != std::string::npos ? ENOSPC : 0;
        });
        const std::string error = carryOn(session).value("error").toString().toStdString();
        infrastructure::setDurableStepFailureForTests(pullsTheStick);  // for the cases after this one
        LibraryEditSession::setCarryOnNoteReadForTesting(nullptr);
        check(error.find("could not be written to the stick, which is full. Nothing was changed. Make room on the stick and press "
                         "Carry On again") != std::string::npos
                  && error.find("plugged in") == std::string::npos,
              "case 6c: it says that the stick is full: " + error);
        check(stick.lines() == before && session->pendingCount() == 1, "case 6c: nothing is written, the change stays staged");
        session->discard();
        std::cout << "case 6c (Carry On on a full stick: said so) done\n";
    }

    // ---- 7. the note names other records: refused ------------------------------------------------------
    if (runs(1, "7")) {
        Stick stick(scratch / "seven");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-seven"), stick);
        check(pullMidSave(session, stick), "case 7: the pull leaves an interrupted save");
        pulled = false;
        const fs::path note = infrastructure::backup::interruptedSaveNote(session->stickBackupDir());
        check(fs::exists(note), "case 7: the note is on the stick");
        infrastructure::backup::FilesystemBackupStore store(session->stickBackupDir());
        write(note, store.backup(stick.files(), "another-save").id + "\n");
        session->setStickPresent(true, QStringLiteral("hardware"));
        const std::string error = carryOn(session).value("error").toString().toStdString();
        check(error.find("Another save has changed this stick since the save that did not finish") != std::string::npos,
              "case 7: the save says another save changed the stick: " + error);
        check(!session->canUndo(), "case 7: and Undo is not offered for that save");
        check(stick.lines() == std::vector<int>{1, 0, 0}, "case 7: nothing is written (lines " + said(stick.lines()) + ")");
        check(session->pendingCount() == 1 && !session->saveFinishesInterruptedFirst(),
              "case 7: the change stays staged, nothing left to put back");
        std::cout << "case 7 (the note names other records: refused) done\n";
    }

    // ---- 7b, 8. the note lost, older, or with an undo's copy named besides: the files decide (#602) ------
    enum class Since { AsLeft, OneChanged, Undone };
    for (const std::string how : {"gone", "empty", "garbage", "older", "with a copy"}) {
        for (const Since since : {Since::AsLeft, Since::OneChanged, Since::Undone}) {
            if (!runs(1, "8")) {
                break;
            }
            const bool older = how == "older";
            const bool lost = !older && how != "with a copy";
            const std::string c = "case 8 (" + how + (since == Since::AsLeft ? ", as left)" : since == Since::Undone ? ", undone)" : ", changed)");
            const QString name = QString::fromStdString(how).replace(QLatin1Char(' '), QLatin1Char('-')) + QString::number(int(since));
            Stick stick(scratch / ("eight-" + name.toStdString()));
            LibraryEditSession *session = open(QStringLiteral("lib-s5-eight-") + name, stick);
            const std::string TreeLine = "the tree edit\n";
            if (older) {
                // Two halves: the older note names the first half's record alone.
                QSignalSpy finished(session, &LibraryEditSession::saveFinished);
                pulled = false;
                session->stage(std::make_unique<LineChange>(stick.files(), false, Line, QStringLiteral("test:first")));
                session->stage(std::make_unique<LineChange>(stick.files(), true, TreeLine, QStringLiteral("test:tree"), true));
                session->save();
                check(!finishOne(finished).value("error").toString().isEmpty() && session->interruptedSave(), c + ": cut off");
                session->setStickPresent(false, QStringLiteral("hardware"));
            } else {
                check(pullMidSave(session, stick), c + ": the pull leaves an interrupted save");
            }
            pulled = false;
            const std::string &line = older ? TreeLine : Line;
            const fs::path note = infrastructure::backup::interruptedSaveNote(session->stickBackupDir());
            const QStringList ours = session->lastSaveBackupIds();
            if (lost) {
                loseNote(session, how);
            } else if (older) {
                check(ours.size() == 2, c + ": a record for each half");
                write(note, ours.front().toStdString() + "\n");
            } else {
                write(note, read(note) + "20990101T000000-copy-of-an-undo\n");
            }
            if (since == Since::OneChanged) {
                write(stick.standIns[0], read(stick.standIns[0]) + "a player wrote this\n");
            } else if (since == Since::Undone) {
                for (const auto &file : stick.standIns) {
                    write(file, Before);
                }
            }
            std::vector<std::string> were;
            for (const auto &file : stick.standIns) {
                were.push_back(read(file));
            }
            session->setStickPresent(true, QStringLiteral("hardware"));
            const QVariantMap summary = carryOn(session);
            const std::string error = summary.value("error").toString().toStdString();
            if (since == Since::AsLeft) {
                check(error.empty() && session->pendingCount() == 0, c + ": carried on: " + error);
                check(stick.lines(line) == std::vector<int>{1, 1, 1}, c + ": the line once in each (lines " + said(stick.lines(line)) + ")");
                check(summary.value("notes").toString().contains(QStringLiteral("Seabass first put back")),
                      c + ": put back first: " + summary.value("notes").toString().toStdString());
                continue;
            }
            for (std::size_t i = 0; i < were.size(); ++i) {
                check(read(stick.standIns[i]) == were[i], c + ": nothing is written (" + std::to_string(i) + ")");
            }
            check((error.find("Seabass's note of the save that did not finish is no longer on the stick as it was") != std::string::npos) == !older
                      && (error.find("make your changes again afterwards") != std::string::npos) == !older,
                  c + ": it says so, but not of an older note: " + error);
            // Undone: every file was written again since, those of the Engine
            // library too, and so none is as the save left it. By its time
            // alone where the save had not come to it: that is what is known.
            check(error.find(since == Since::Undone ? "the rekordbox and Engine libraries" : "the rekordbox library") != std::string::npos
                      && error.find("did not write anything") != std::string::npos
                      && error.find("Undo Last Save") != std::string::npos,
                  c + ": what, and what to do: " + error);
            infrastructure::backup::FilesystemBackupStore store(session->stickBackupDir());
            for (const QString &id : ours) {
                check(store.isRestorable(id.toStdString()), c + ": the backup is kept");
            }
            check(session->pendingCount() == 1 && session->saveFinishesInterruptedFirst() && session->canUndo()
                      && session->lastSaveBackupIds() == ours,
                  c + ": the change stays staged, the undo offered");
        }
    }
    std::cout << "case 8 (the note lost, older or longer: the files decide) done\n";

    // ---- 8a. the note lost, and a database the save has no stamp of (#602) -------------------------------
    // As after a real pull: it could not be seen when the save ended.
    // Another Seabass may have finished a save in it alone, so that what is
    // known is as left: nothing is put back, and Undo Last Save asks. The same
    // after `seabass-cli --force`, which leaves the note saying so (#603).
    enum class Left { NoNote, AnotherToo, WrittenSince };
    for (const Left left : {Left::NoNote, Left::AnotherToo, Left::WrittenSince}) {
        for (const bool written : {false, true}) {
            if (!runs(1, "8a")) {
                break;
            }
            const std::string c = std::string("case 8a (") + (left == Left::NoNote ? "note gone" : left == Left::AnotherToo ? "another record named too" : "a forced write finished")
                + (written ? ", m.db written elsewhere)" : ")");
            const QString name = QString::number(int(left)) + QString::number(int(written));
            Stick stick(scratch / ("eight-a-" + name.toStdString()), Pullable::OneFolder);
            const fs::path folder = stick.engine / "dbdir";
            makePullable(folder);
            const fs::path db = folder / "m.db";
            write(db, Before);
            LibraryEditSession *session = open(QStringLiteral("lib-s5-8a-") + name, stick);
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            pulled = false;
            onPull = [&folder] { pull(folder); };
            check(session->stage(std::make_unique<LineChange>(
                      std::vector<std::string>{pathToUtf8(stick.standIns[0]), pathToUtf8(db)}, true)),
                  c + ": the change stages");
            session->save();
            finishOne(finished);
            onPull = nullptr;
            session->setStickPresent(false, QStringLiteral("hardware"));
            pulled = false;
            putBack(folder);
            const std::string pdbLeft = read(stick.standIns[0]);
            const std::string dbThere = written ? std::string(Before) + "saved in another Seabass\n" : Before;
            if (written) {
                write(db, dbThere);
            }
            const QStringList ours = session->lastSaveBackupIds();
            infrastructure::backup::FilesystemBackupStore store(session->stickBackupDir());
            if (left == Left::WrittenSince) {
                check(infrastructure::backup::noteSaveInProgress(
                          session->stickBackupDir(), infrastructure::backup::interruptedSaveRecords(session->stickBackupDir()), true),
                      c + ": the note says so");
            } else if (left == Left::AnotherToo) {
                const fs::path note = infrastructure::backup::interruptedSaveNote(session->stickBackupDir());
                write(note, read(note) + store.backup({pathToUtf8(db)}, "another-save").id + "\n");
            } else {
                loseNote(session, "gone");
            }
            session->setStickPresent(true, QStringLiteral("hardware"));
            check(session->saveFinishesInterruptedFirst() && !session->carryOnUnknownFiles().isEmpty(),
                  c + ": Carry On is offered, with a file it knows nothing of");
            const std::string error = carryOn(session).value("error").toString().toStdString();
            check(error.find("Seabass can't tell how that save left the Engine library") != std::string::npos
                      && error.find("use Undo Last Save") != std::string::npos
                      && error.find("make your changes again afterwards") != std::string::npos,
                  c + ": it says what, and what to do: " + error);
            check(read(stick.standIns[0]) == pdbLeft && read(db) == dbThere, c + ": nothing is written");
            check(session->pendingCount() == 1 && session->canUndo() && session->lastSaveBackupIds() == ours
                      && store.isRestorable(ours.front().toStdString()),
                  c + ": the change stays staged, the backup and its undo too");
            session->discard();
            if (written) {
                const QVariantMap summary = undo(session);
                check(summary.value("undoQuestion").toString().contains(QStringLiteral("the Engine library")) && read(db) == dbThere,
                      c + ": the undo asks about the newer m.db: " + summary.value("undoQuestion").toString().toStdString()
                          + summary.value("error").toString().toStdString());
                session->declineUndoQuestion();
            } else {
                const QVariantMap summary = undoAnsweringYes(session);
                check(summary.value("error").toString().isEmpty() && read(stick.standIns[0]) == Before && read(db) == Before,
                      c + ": undone: " + summary.value("error").toString().toStdString());
            }
        }
    }
    std::cout << "case 8a (the note lost, and a file without a stamp: nothing written, the undo asks) done\n";

    // ---- 8c. an undo that goes back whole leaves the note it wrote (#600) --------------------------------
    // The pull took the note; the undo, or Carry On's put-back, wrote it
    // anew and then failed. That save is as unfinished as before, and a
    // session opened later has only the note. A finished save's undo that
    // goes back leaves none.
    for (const std::string which : {"undo", "carry on", "finished"}) {
        if (!runs(1, "8c")) {
            break;
        }
        const std::string c = "case 8c (" + which + ")";
        const QString name = QString::fromStdString(which.substr(0, 4)).trimmed();
        Stick stick(scratch / ("eight-c-" + name.toStdString()));
        LibraryEditSession *session = open(QStringLiteral("lib-s5-8c-") + name, stick);
        if (which == "finished") {
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            pulled = false;
            session->stage(std::make_unique<LineChange>(stick.files(), false));
            session->save();
            check(finishOne(finished).value("error").toString().isEmpty(), c + ": saved");
        } else {
            check(pullMidSave(session, stick), c + ": the pull leaves an interrupted save");
            pulled = false;
            loseNote(session, "gone");
            session->setStickPresent(true, QStringLiteral("hardware"));
            if (which == "undo") {
                session->discard();
            }
        }
        const std::vector<int> lines = stick.lines();
        const QStringList ours = session->lastSaveBackupIds();
        const fs::path note = infrastructure::backup::interruptedSaveNote(session->stickBackupDir());
        bool failedOnce = false;
        bool noted = false;
        infrastructure::setDurableStepFailureForTests([&](const std::string &path, infrastructure::DurableStep step) {
            if (!failedOnce && step == infrastructure::DurableStep::Write && path.find("stand-in-pdb") != std::string::npos
                && path.find("/Seabass/") == std::string::npos) {
                failedOnce = true;
                noted = fs::exists(note);
                return ENOSPC;
            }
            return 0;
        });
        const QVariantMap summary = which == "carry on" ? carryOn(session) : undo(session);
        infrastructure::setDurableStepFailureForTests(pullsTheStick);
        check(failedOnce && noted && !summary.value("error").toString().isEmpty() && stick.lines() == lines && session->canUndo(),
              c + ": the note was written, then it failed and went back whole: " + summary.value("error").toString().toStdString()
                  + summary.value("undoQuestion").toString().toStdString());
        QStringList named;
        for (const std::string &id : infrastructure::backup::interruptedSaveRecords(session->stickBackupDir())) {
            named << QString::fromStdString(id);
        }
        check(named == (which == "finished" ? QStringList() : ours), c + ": what the note names after it: " + named.join(QLatin1Char(' ')).toStdString());
    }
    std::cout << "case 8c (an undo that goes back whole leaves the note it wrote) done\n";

    // ---- 8b. Undo Last Save with the note lost by the pull (#600) ---------------------------------------
    // In the session that saved, the files prove themselves: as the save
    // left them, no question. One that does not is asked about, and the
    // note is said first.
    for (const char *how : {"gone", "empty", "garbage"}) {
        for (const bool changed : {false, true}) {
            if (!runs(1, "8b")) {
                break;
            }
            const std::string c = std::string("case 8b (") + how + (changed ? ", a file changed)" : ")");
            Stick stick(scratch / (std::string("eight-b-") + how + (changed ? "-changed" : "")));
            LibraryEditSession *session = open(QStringLiteral("lib-s5-8b-%1-%2").arg(QLatin1String(how)).arg(changed), stick);
            check(pullMidSave(session, stick), c + ": the pull leaves an interrupted save");
            pulled = false;
            loseNote(session, how);
            const std::string newer = read(stick.standIns[0]) + "a player wrote this\n";
            if (changed) {
                write(stick.standIns[0], newer);
            }
            session->setStickPresent(true, QStringLiteral("hardware"));
            session->discard();
            check(session->canUndo() && session->interruptedSave(), c + ": the undo is offered");
            const QVariantMap summary = undo(session);
            const QString asked = summary.value("undoQuestion").toString();
            if (!changed) {
                check(asked.isEmpty() && summary.value("error").toString().isEmpty() && stick.asBefore() && !session->canUndo(),
                      c + ": undone without a question: " + asked.toStdString() + summary.value("error").toString().toStdString());
            } else {
                check(asked.startsWith(QStringLiteral("Seabass's note of the save to be undone ")),
                      c + ": it asks, the note first: " + asked.toStdString() + summary.value("error").toString().toStdString());
                check(read(stick.standIns[0]) == newer && session->canUndo(), c + ": nothing written, still offered");
                session->declineUndoQuestion();
            }
            std::cout << c << " said: " << (asked.isEmpty() ? "nothing, undone" : asked.toStdString()) << "\n";
        }
    }
    if (runs(1, "8b")) {
        std::cout << "case 8b (Undo Last Save with the note lost) done\n";
    }

    // ---- 9. two halves, cut off in the second: the first stays saved -----------------------------------
    for (const bool tight : {false, true}) {
        if (!runs(1, "9")) {
            break;
        }
        const std::string c9 = tight ? "case 9b (short of room)" : "case 9";
        seabass::infrastructure::backup::StickSpace space;
        space.capacityBytes = std::uint64_t{64} << 30;
        space.freeBytes = tight ? 1 : std::uint64_t{60} << 30;
        seabass::gui::SaveContext::setDefaultMeasuredSpaceForTesting(space);
        Stick stick(scratch / (tight ? "nine-tight" : "nine"));
        LibraryEditSession *session = open(QString::fromStdString(tight ? "lib-s5-nine-tight" : "lib-s5-nine"), stick);
        const std::string TreeLine = "the tree edit\n";
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulled = false;
        check(session->stage(std::make_unique<LineChange>(stick.files(), false, Line, QStringLiteral("test:first"))),
              c9 + ": the first edit stages");
        check(session->stage(std::make_unique<LineChange>(stick.files(), true, TreeLine, QStringLiteral("test:tree"), true)),
              c9 + ": the tree edit stages");
        session->save();
        const QVariantMap cut = finishOne(finished);
        session->setStickPresent(false, QStringLiteral("hardware"));
        check(!cut.value("error").toString().isEmpty() && session->pendingCount() == 1
                  && stick.lines() == std::vector<int>{1, 1, 1} && stick.lines(TreeLine) == std::vector<int>{1, 0, 0},
              c9 + ": the first half is in, the second cut off (lines " + said(stick.lines()) + "/ "
                  + said(stick.lines(TreeLine)) + ")");
        pulled = false;
        session->setStickPresent(true, QStringLiteral("hardware"));
        // The cut-off save's two records, the first half's first; and, as
        // the put-back ends (before Carry On's own save makes its copies),
        // which of them are still there.
        std::vector<fs::path> halves;
        {
            std::error_code ec;
            for (const auto &entry : fs::directory_iterator(stick.root / "Seabass" / "backups", ec)) {
                if (entry.is_directory()) {
                    halves.push_back(entry.path());
                }
            }
            std::sort(halves.begin(), halves.end());
        }
        check(halves.size() == 2, c9 + ": a record for each half (" + std::to_string(halves.size()) + ")");
        int putBackEnds = 0;
        bool firstThere = false;
        bool secondThere = false;
        LibraryEditSession::setFollowUpHookForTesting([&](LibraryEditSession::FollowUpPoint point) {
            if (point == LibraryEditSession::FollowUpPoint::SaveFinished && ++putBackEnds == 1 && halves.size() == 2) {
                firstThere = fs::exists(halves[0]);
                secondThere = fs::exists(halves[1]);
            }
        });
        const QVariantMap summary = carryOn(session);
        LibraryEditSession::setFollowUpHookForTesting({});
        check(summary.value("error").toString().isEmpty(),
              c9 + ": the save ends well: " + summary.value("error").toString().toStdString());
        check(summary.value("putBackFirst").toBool(), c9 + ": and says that it put something back first");
        // The cut-off half's record is the newest automatic one as the
        // put-back ends, which the tidy-up keeps there in any case; it may
        // go once Carry On's own save has made its record, the first
        // half's never.
        check(firstThere && secondThere, c9 + ": both records stay through the put-back");
        check(fs::exists(halves[0]), c9 + ": the first half's record stays after Carry On");
        check(fs::exists(halves[1]) != tight,
              c9 + (tight ? ": short of room, the cut-off half's record has gone after Carry On"
                          : ": with room, the cut-off half's record stays"));
        check(stick.lines() == std::vector<int>{1, 1, 1} && stick.lines(TreeLine) == std::vector<int>{1, 1, 1},
              c9 + ": the first half stays saved, the second is in once (lines " + said(stick.lines()) + "/ "
                  + said(stick.lines(TreeLine)) + ")");
        check(session->pendingCount() == 0, c9 + ": nothing staged");
        const QVariantMap undone = undo(session);
        check(undone.value("error").toString().isEmpty() && stick.asBefore(),
              c9 + ": Undo Last Save takes the stick back to before both halves (lines " + said(stick.lines()) + "/ "
                  + said(stick.lines(TreeLine)) + ") " + undone.value("error").toString().toStdString());
        seabass::gui::SaveContext::setDefaultMeasuredSpaceForTesting(std::nullopt);
        std::cout << c9 << " (two halves, cut off in the second: the first stays saved) done\n";
    }

    // ---- 10. byte for byte, in every format's folder; made files gone ----------------------------------
    if (runs(1, "10")) {
        Stick stick(scratch / "ten", Pullable::OneFolder);
        std::vector<std::string> before;
        for (std::size_t i = 0; i < stick.standIns.size(); ++i) {
            std::string bytes = "format " + std::to_string(i) + std::string("\0\x01\xff\r\n", 5) + Before;
            write(stick.standIns[i], bytes);
            before.push_back(bytes);
        }
        // Each made file in a folder of its own: the pull hides that folder
        // (below), as a stick that is gone hides everything.
        const std::vector<fs::path> made{stick.pioneer / "rekordbox" / "made-pdb" / "made",
                                         stick.pioneer / "rekordbox" / "made-onelibrary" / "made",
                                         stick.engine / "Database2" / "made-engine" / "made"};
        std::vector<std::string> madeUtf8;
        for (const auto &file : made) {
            makePullable(file.parent_path());
            madeUtf8.push_back(pathToUtf8(file));
        }
        LibraryEditSession *session = open(QStringLiteral("lib-s5-ten"), stick);
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulled = false;
        // The test's pull refuses writes, not removals. So the pull takes
        // the made files' folders with it, as a stick that is gone takes
        // everything: the rollback finds nothing to remove, and the files
        // stay for the restore below to remove.
        onPull = [&made] {
            for (const auto &file : made) {
                pull(file.parent_path());
            }
        };
        // One change makes the files, the next is cut off: what the first
        // made stays, as the rollback of a whole save cannot run either.
        check(session->stage(std::make_unique<LineChange>(std::vector<std::string>{}, false, Line,
                                                          QStringLiteral("test:make"), false, madeUtf8))
                  && session->stage(std::make_unique<LineChange>(stick.files(), true)),
              "case 10: the changes stage");
        session->save();
        const QVariantMap cut = finishOne(finished);
        session->setStickPresent(false, QStringLiteral("hardware"));
        onPull = nullptr;
        pulled = false;
        // The stick back: its folders as they were.
        for (const auto &file : made) {
            putBack(file.parent_path());
        }
        check(!cut.value("error").toString().isEmpty() && read(stick.standIns[0]) != before[0],
              "case 10: the cut-off save wrote the first stand-in (lines " + said(stick.lines()) + ") "
                  + cut.value("error").toString().toStdString());
        for (const auto &file : made) {
            check(fs::exists(file), "case 10: " + pathToUtf8(file.parent_path().filename())
                                        + ", made by the cut-off save, is still on the stick");
        }
        // Stops after the restore, so the stick shows what the restore left.
        LibraryEditSession::setCarryOnCheckForTesting(
            [](const std::string &, const std::string &) { return std::vector<std::string>{"stopped by the test"}; });
        // Called only for a file that is there, just before it is removed.
        std::vector<std::string> removing;
        infrastructure::backup::FilesystemBackupStore::setBeforeRemoveEntryForTesting(
            [&removing](const std::string &target) { removing.push_back(target); });
        session->setStickPresent(true, QStringLiteral("hardware"));
        const std::string error = carryOn(session).value("error").toString().toStdString();
        infrastructure::backup::FilesystemBackupStore::setBeforeRemoveEntryForTesting(nullptr);
        LibraryEditSession::setCarryOnCheckForTesting(nullptr);
        check(error.find("stopped by the test") != std::string::npos, "case 10: the restore ran, then the check: " + error);
        for (std::size_t i = 0; i < stick.standIns.size(); ++i) {
            check(read(stick.standIns[i]) == before[i],
                  "case 10: " + pathToUtf8(stick.standIns[i].filename()) + " is byte for byte as before the save");
        }
        for (const auto &file : made) {
            const std::string name = pathToUtf8(file.parent_path().filename());
            check(std::find(removing.begin(), removing.end(), pathToUtf8(file)) != removing.end(),
                  "case 10: the restore removed " + name + ", there when it began");
            check(!fs::exists(file), "case 10: " + name + ", made by the save, is gone");
        }
        check(session->pendingCount() == 2, "case 10: the changes stay staged");
        std::cout << "case 10 (byte for byte in every format, made files gone) done\n";
    }

    // ---- 11. Cancel during the check ends at once ------------------------------------------------------
    if (runs(1, "11")) {
        Stick stick(scratch / "eleven");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-eleven"), stick);
        check(pullMidSave(session, stick), "case 11: the pull leaves an interrupted save");
        pulled = false;
        session->setStickPresent(true, QStringLiteral("hardware"));
        checkEntered = false;
        checkReleased = false;
        LibraryEditSession::setCarryOnCheckForTesting(slowCheck);
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->confirmCarryOn();
        session->save();
        waitUntil([&] { return checkEntered || !finished.isEmpty(); });
        check(checkEntered, "case 11: the check started");
        QElapsedTimer stopping;
        stopping.start();
        session->cancelWrite();
        const QVariantMap summary = finishOne(finished);
        const qint64 took = stopping.elapsed();
        checkReleased = true;
        LibraryEditSession::setCarryOnCheckForTesting(nullptr);
        check(summary.value("cancelled").toBool(), "case 11: the save says it was cancelled");
        check(took < 2000, "case 11: and ends at once, not when the check returns (" + std::to_string(took) + " ms)");
        check(stick.asBefore() && session->pendingCount() == 1 && !session->writing(),
              "case 11: put back, the change staged, not writing (lines " + said(stick.lines()) + ")");
        std::cout << "case 11 (Cancel during the check ends at once) done\n";
    }

    // ---- 12. a check that does not answer in time ends the save ----------------------------------------
    if (runs(1, "12")) {
        Stick stick(scratch / "twelve");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-twelve"), stick);
        check(pullMidSave(session, stick), "case 12: the pull leaves an interrupted save");
        pulled = false;
        session->setStickPresent(true, QStringLiteral("hardware"));
        checkEntered = false;
        checkReleased = false;
        LibraryEditSession::setCarryOnCheckForTesting(slowCheck);
        LibraryEditSession::setCarryOnCheckLimitForTesting(1500);
        QElapsedTimer waited;
        waited.start();
        const std::string error = carryOn(session).value("error").toString().toStdString();
        const qint64 took = waited.elapsed();
        checkReleased = true;
        LibraryEditSession::setCarryOnCheckForTesting(nullptr);
        LibraryEditSession::setCarryOnCheckLimitForTesting(60000);
        check(error.find("in time") != std::string::npos, "case 12: the save says the stick did not answer: " + error);
        check(took < 8000, "case 12: within the limit, not when the check returns (" + std::to_string(took) + " ms)");
        check(stick.asBefore() && session->pendingCount() == 1,
              "case 12: put back, the change staged (lines " + said(stick.lines()) + ")");
        std::cout << "case 12 (no answer in time ends the save) done\n";
    }

    // ---- 13. Save All from the quit dialog --------------------------------------------------------------
    if (runs(1, "13")) {
        registry.discardAll();
        Stick stick(scratch / "thirteen");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-thirteen"), stick);
        check(pullMidSave(session, stick), "case 13: the pull leaves an interrupted save");
        pulled = false;
        session->setStickPresent(true, QStringLiteral("hardware"));
        check(registry.carryOnBeforeSave(), "case 13: the quit dialog is told a save carries on first");
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        registry.saveAll(false);
        const std::string error = finishOne(finished).value("error").toString().toStdString();
        check(error.find("did not finish") != std::string::npos, "case 13: Save All not asked is refused: " + error);
        check(stick.lines() == std::vector<int>{1, 0, 0}, "case 13: and writes nothing (lines " + said(stick.lines()) + ")");
        registry.saveAll(true);
        const QVariantMap summary = finishOne(finished);
        check(summary.value("error").toString().isEmpty(),
              "case 13: Save All asked carries on: " + summary.value("error").toString().toStdString());
        check(stick.lines() == std::vector<int>{1, 1, 1}, "case 13: the line once in each (lines " + said(stick.lines()) + ")");
        check(!registry.carryOnBeforeSave(), "case 13: and nothing left to carry on with");
        std::cout << "case 13 (Save All from the quit dialog) done\n";
    }

    // ---- 14. a file that could not be seen is named --------------------------------------------------
    if (runs(1, "14")) {
        registry.discardAll();
        Stick stick(scratch / "fourteen", Pullable::OneFolder);
        const fs::path folder = stick.pioneer / "rekordbox" / "dbdir";
        makePullable(folder);
        write(folder / "x.db", Before);
        LibraryEditSession *session = open(QStringLiteral("lib-s5-fourteen"), stick);
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulled = false;
        // The pull takes the database's folder with it: nothing about x.db
        // can be seen when the save ends.
        onPull = [&folder] { pull(folder); };
        check(session->stage(std::make_unique<LineChange>(
                  std::vector<std::string>{pathToUtf8(stick.standIns[0]), pathToUtf8(folder / "x.db")}, true)),
              "case 14: the change stages");
        session->save();
        const QVariantMap cut = finishOne(finished);
        onPull = nullptr;
        session->setStickPresent(false, QStringLiteral("hardware"));
        pulled = false;
        putBack(folder);
        session->setStickPresent(true, QStringLiteral("hardware"));
        check(!cut.value("error").toString().isEmpty() && session->saveFinishesInterruptedFirst(),
              "case 14: the pull leaves an interrupted save: " + cut.value("error").toString().toStdString());
        const QStringList unknown = session->carryOnUnknownFiles();
        check(unknown == QStringList{QStringLiteral("the rekordbox library")},
              "case 14: x.db, its -wal and its -journal are named once, by what they are (#418): "
                  + unknown.join(QStringLiteral(", ")).toStdString());
        check(registry.carryOnUnknownFiles() == unknown,
              "case 14: and so is the quit dialog: "
                  + registry.carryOnUnknownFiles().join(QStringLiteral(", ")).toStdString());
        session->discard();
        check(registry.carryOnUnknownFiles().isEmpty(), "case 14: after Discard nothing is named");
        std::cout << "case 14 (a file that could not be seen is named) done\n";
    }

    // ---- 15. a background save cut off by a pull (#371 with #232) --------------------------------------
    // The bar says the stick went (one line, "pulled", not a plain
    // failure), and once the very stick is back the page offers Carry On.
    // Nothing runs by itself: a background save nobody confirmed is
    // refused, and only the yes to Carry On puts the cut-off save back
    // and writes the rest.
    if (runs(1, "15")) {
        Stick stick(scratch / "fifteen");
        const QString id = QStringLiteral("lib-s5-fifteen");
        LibraryEditSession *session = open(id, stick);
        for (const QVariant &line : registry.backgroundResults()) {
            registry.dismissBackgroundResult(line.toMap().value("id").toInt());
        }
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulled = false;
        check(session->stage(std::make_unique<LineChange>(stick.files(), true)), "case 15: a change staged");
        session->setBackgroundTag(QStringLiteral("sync"));
        session->saveInBackground();
        const QVariantMap summary = finishOne(finished);
        check(summary.value("passive").toBool() && !summary.value("error").toString().isEmpty(),
              "case 15: the background save is cut off: " + summary.value("error").toString().toStdString());
        // The stick list hears of the pull after the save has failed.
        registry.onStickRemoved(id, QStringLiteral("S5"));
        QVariantList mine;
        for (const QVariant &line : registry.backgroundResults()) {
            if (line.toMap().value("libraryId").toString() == id) {
                mine.append(line);
            }
        }
        check(mine.size() == 1, "case 15: one line on the bar, got " + std::to_string(mine.size()));
        const QVariantMap line = mine.value(0).toMap();
        check(line.value("kind").toString() == QStringLiteral("pulled"),
              "case 15: said as pulled, not as a failure: " + line.value("kind").toString().toStdString() + ": "
                  + line.value("text").toString().toStdString());
        check(line.value("interrupted").toBool(), "case 15: and as cut off partway");
        check(registry.stickRemovedSession() == nullptr, "case 15: no modal notice as well");
        pulled = false;
        registry.onStickReturned(id, QStringLiteral("hardware"), pathToQString(stick.root));
        check(session->interruptedSave() && session->saveFinishesInterruptedFirst(),
              "case 15: back, the page offers Carry On");
        check(stick.lines() == std::vector<int>{1, 0, 0} && session->pendingCount() == 1 && !session->writing(),
              "case 15: nothing ran by itself (lines " + said(stick.lines()) + ")");
        session->setBackgroundTag(QStringLiteral("sync"));
        session->saveInBackground();
        check(!session->writing() && stick.lines() == std::vector<int>{1, 0, 0},
              "case 15: a background save nobody confirmed is refused (lines " + said(stick.lines()) + ")");
        // Its refusal was told as a save that ended: not the one waited for next.
        finished.clear();
        // The page's Save, the question answered with Carry On.
        session->confirmCarryOn();
        session->setBackgroundTag(QStringLiteral("sync"));
        session->saveInBackground();
        const QVariantMap carried = finishOne(finished);
        check(carried.value("error").toString().isEmpty(),
              "case 15: Carry On ends well: " + carried.value("error").toString().toStdString());
        check(stick.lines() == std::vector<int>{1, 1, 1} && session->pendingCount() == 0 && !session->interruptedSave(),
              "case 15: each stand-in carries the line once (lines " + said(stick.lines()) + ")");
        for (const QVariant &l : registry.backgroundResults()) {
            const QVariantMap m = l.toMap();
            check(m.value("libraryId").toString() != id || m.value("kind").toString() != QStringLiteral("failed"),
                  "case 15: no failed line for it: " + m.value("text").toString().toStdString());
        }
        std::cout << "case 15 (a background save cut off by a pull) done\n";
    }

    // ---- 16. a save of the stick while another save copies from it (#371) ------------------------------
    // Every way a save of the stick starts is refused while a save of
    // another stick reads its library: Save, Save in the background, Save
    // All, Undo Last Save and Carry On. Nothing is written, what is staged
    // stays, and each goes through once that save is over.
    if (runs(1, "16")) {
        registry.discardAll();
        Stick stick(scratch / "sixteen");
        Stick other(scratch / "sixteen-b");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-sixteen"), stick);
        LibraryEditSession *reader = open(QStringLiteral("lib-s5-sixteen-b"), other);
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        QSignalSpy readerFinished(reader, &LibraryEditSession::saveFinished);
        const auto readerReads = [&] {
            readEntered = false;
            readGo = false;
            reader->stage(std::make_unique<ReadsLibraryChange>(pathToQString(stick.pioneer)));
            reader->save();
            return waitUntil([&] { return readEntered.load(); });
        };
        const auto readerDone = [&] {
            readGo = true;
            return finishOne(readerFinished).value("error").toString().isEmpty();
        };
        const std::string why = "that copy tracks from";
        const auto refused = [&](const std::string &how) {
            const std::string error = finishOne(finished).value("error").toString().toStdString();
            check(error.find(why) != std::string::npos && error.find("Nothing was written") != std::string::npos,
                  "case 16: " + how + " is refused, saying why: " + error);
            check(!session->writing(), "case 16: " + how + ": nothing runs");
        };

        check(readerReads(), "case 16: the other stick's save reads this one");
        check(session->stage(std::make_unique<LineChange>(stick.files(), false)), "case 16: a change staged");
        session->save();
        refused("Save");
        session->setBackgroundTag(QStringLiteral("sync"));
        session->saveInBackground();
        refused("a background save");
        registry.saveAll(false);
        refused("Save All");
        check(stick.asBefore() && session->pendingCount() == 1, "case 16: nothing written, the change stays staged");
        check(readerDone(), "case 16: the other save ends whole");
        session->save();
        check(finishOne(finished).value("error").toString().isEmpty() && stick.lines() == std::vector<int>{1, 1, 1},
              "case 16: then the save goes through (lines " + said(stick.lines()) + ")");

        check(readerReads(), "case 16: the other stick's save reads this one again");
        session->undoLastSave();
        refused("Undo Last Save");
        check(stick.lines() == std::vector<int>{1, 1, 1} && session->canUndo(), "case 16: the save is still there to undo");
        check(readerDone(), "case 16: the other save ends");
        check(undo(session).value("error").toString().isEmpty() && stick.asBefore(), "case 16: then Undo goes through");

        check(pullMidSave(session, stick), "case 16: a pull leaves an interrupted save");
        finished.clear();  // Undo's and the cut-off save's own endings
        pulled = false;
        session->setStickPresent(true, QStringLiteral("hardware"));
        check(readerReads(), "case 16: the other stick's save reads this one once more");
        session->confirmCarryOn();
        session->save();
        refused("Carry On");
        check(stick.lines() == std::vector<int>{1, 0, 0} && session->saveFinishesInterruptedFirst(),
              "case 16: nothing put back, Carry On still offered (lines " + said(stick.lines()) + ")");
        check(readerDone(), "case 16: the other save ends");
        check(carryOn(session).value("error").toString().isEmpty() && stick.lines() == std::vector<int>{1, 1, 1},
              "case 16: then Carry On goes through (lines " + said(stick.lines()) + ")");
        std::cout << "case 16 (a save of the stick while another save copies from it) done\n";
    }

    // ---- 17. the restore cut off too, its files spelled another way than the save's ---------------------
    // A save names its files as its writer does (Engine's with forward
    // slashes on Windows too), the restore as the record resolves them
    // (backslashes there, no "." anywhere).
    if (runs(1, "17")) {
        Stick stick(scratch / "seventeen");
        std::vector<std::string> spelled;
        for (const auto &file : stick.standIns) {
            spelled.push_back(pathToGenericUtf8(file.parent_path() / "." / file.filename()));
        }
        LibraryEditSession *session = open(QStringLiteral("lib-s5-seventeen"), stick);
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulled = false;
        check(session->stage(std::make_unique<LineChange>(spelled, true)), "case 17: the change stages");
        session->save();
        const QVariantMap cut = finishOne(finished);
        session->setStickPresent(false, QStringLiteral("hardware"));
        check(!cut.value("error").toString().isEmpty() && session->interruptedSave()
                  && stick.lines() == std::vector<int>{1, 0, 0},
              "case 17: the pull leaves an interrupted save (lines " + said(stick.lines()) + ")");
        pulled = false;
        session->setStickPresent(true, QStringLiteral("hardware"));
        // The stick goes again once the restore has put the first one back.
        pullWhen = [&stick] { return read(stick.standIns[0]) == Before; };
        const std::string again = carryOn(session).value("error").toString().toStdString();
        pullWhen = nullptr;
        session->setStickPresent(false, QStringLiteral("hardware"));
        check(!again.empty() && stick.asBefore() && session->saveFinishesInterruptedFirst(),
              "case 17: the restore is cut off after its first file, Carry On still offered (lines "
                  + said(stick.lines()) + ") " + again);
        pulled = false;
        session->setStickPresent(true, QStringLiteral("hardware"));
        const std::string error = carryOn(session).value("error").toString().toStdString();
        check(error.empty(), "case 17: what the restore wrote is not something else's change: " + error);
        check(stick.lines() == std::vector<int>{1, 1, 1}, "case 17: the line once in each (lines " + said(stick.lines()) + ")");
        std::cout << "case 17 (the restore cut off too, its files spelled another way) done\n";
    }

    // ---- 18. Undo restores the records its save made, known by identity --------------------------------
    if (runs(1, "18")) {
        const auto backupsOf = [](const Stick &stick) { return stick.root / "Seabass" / "backups"; };
        const auto recordsOf = [&](const Stick &stick) {
            std::vector<fs::path> out;
            std::error_code ec;
            for (const auto &entry : fs::directory_iterator(backupsOf(stick), ec)) {
                if (entry.is_directory()) {
                    out.push_back(entry.path());
                }
            }
            std::sort(out.begin(), out.end());
            return out;
        };
        const auto plainSave = [&](LibraryEditSession *session, const Stick &stick, const QString &id) {
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            pulled = false;
            session->stage(std::make_unique<LineChange>(stick.files(), false, Line, id));
            session->save();
            return finishOne(finished);
        };
        // 18a. A record of the last save is gone: nothing is restored.
        {
            Stick stick(scratch / "eighteen-a");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-18a"), stick);
            const QVariantMap saved = plainSave(session, stick, QStringLiteral("test:18a"));
            check(saved.value("error").toString().isEmpty() && stick.lines() == std::vector<int>{1, 1, 1}, "case 18a: saved");
            const std::vector<fs::path> made = recordsOf(stick);
            check(made.size() == 1, "case 18a: one record");
            for (const fs::path &record : made) {
                fs::remove_all(record);
            }
            const QVariantMap undone = undo(session);
            const QString error = undone.value("error").toString();
            const QString expected =
                QStringLiteral("Undo Last Save needs 1 of its 1 backup(s), and they are no longer on the stick as the last "
                               "save made them (%1). Nothing was restored, and the stick stays as it is now. If you have "
                               "a full backup of this stick from before the save, you can restore it in Manage Backups. The offer to "
                               "undo goes once your next save has finished.")
                    .arg(made.empty() ? QString() : pathToQString(made.front().filename()));
            check(error == expected, "case 18a: Undo says what, why and what next, as the user sees it: " + error.toStdString());
            check(stick.lines() == std::vector<int>{1, 1, 1}, "case 18a: and restores nothing");
            session->discard();
            std::cout << "case 18a (a record gone: nothing restored) done\n";
        }
        // 18b. Another record took the name of the last save's record: it
        // is not taken for it.
        {
            Stick stick(scratch / "eighteen-b");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-18b"), stick);
            const QVariantMap saved = plainSave(session, stick, QStringLiteral("test:18b"));
            check(saved.value("error").toString().isEmpty(), "case 18b: saved");
            const std::vector<fs::path> made = recordsOf(stick);
            check(!made.empty(), "case 18b: the save made a record");
            // Another record (as another Seabass would make one), under the
            // name of the save's own: it holds the stand-ins as they are now.
            infrastructure::backup::FilesystemBackupStore store(pathToUtf8(backupsOf(stick)));
            const auto other = store.backup(stick.files(), "other");
            fs::remove_all(made.front());
            fs::rename(pathFromUtf8(other.path), made.front());
            const QVariantMap undone = undo(session);
            const QString error = undone.value("error").toString();
            check(error.contains(QStringLiteral("another backup was made under the same name since")),
                  "case 18b: Undo refuses, saying why: " + error.toStdString());
            check(stick.lines() == std::vector<int>{1, 1, 1}, "case 18b: and restores nothing (lines " + said(stick.lines()) + ")");
            session->discard();
            std::cout << "case 18b (another record under the same name: refused) done\n";
        }
        // 18c. A record name is never made twice by one Seabass, even in
        // the same second once the first record is gone.
        {
            Stick stick(scratch / "eighteen-c");
            infrastructure::backup::FilesystemBackupStore store(pathToUtf8(backupsOf(stick)));
            bool sameSecond = false;
            for (int attempt = 0; attempt < 5 && !sameSecond; ++attempt) {
                const auto first = store.backup(stick.files(), "twice");
                store.remove(first.id);
                const auto second = store.backup(stick.files(), "twice");
                sameSecond = first.id.substr(0, 15) == second.id.substr(0, 15);
                check(second.id != first.id, "case 18c: a new name, not " + first.id);
                check(!second.identity.empty() && second.identity != first.identity, "case 18c: and its own identity");
                store.remove(second.id);
            }
            check(sameSecond, "case 18c: two records were made within one second");
            std::cout << "case 18c (a record name is never made twice) done\n";
        }
        // 18d. A record made before 1.1, with no identity, taken up from an
        // interrupted save's note: undone by its name, as before.
        {
            Stick stick(scratch / "eighteen-d");
            LibraryEditSession *first = open(QStringLiteral("lib-s5-18d"), stick);
            check(pullMidSave(first, stick), "case 18d: the pull leaves an interrupted save");
            first->discard();
            registry.closeSession(QStringLiteral("lib-s5-18d"));
            pulled = false;
            int stripped = 0;
            for (const fs::path &record : recordsOf(stick)) {
                stripped += fs::remove(record / ".identity") ? 1 : 0;
            }
            check(stripped > 0, "case 18d: the records lose their identity, as one made before 1.1 has none");
            LibraryEditSession *later = open(QStringLiteral("lib-s5-18d-later"), stick);
            later->setStickPresent(false, QStringLiteral("hardware"));
            later->setStickPresent(true, QStringLiteral("hardware"));
            check(later->canUndo(), "case 18d: a later session takes the interrupted save up");
            QString asked;
            const QVariantMap undone = undoAnsweringYes(later, &asked);
            check(asked.startsWith(CannotTell), "case 18d: found after a restart: asked " + asked.toStdString());
            check(undone.value("error").toString().isEmpty() && stick.asBefore(),
                  "case 18d: and undoes it by name (lines " + said(stick.lines()) + ") "
                      + undone.value("error").toString().toStdString());
            std::cout << "case 18d (a record without identity: undone as before) done\n";
        }
        // 18e. The record is there, its identity file is empty (as one a
        // pull left unread would be): refused, and not said to be another
        // record, only that Seabass cannot recognise it.
        {
            Stick stick(scratch / "eighteen-e");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-18e"), stick);
            const QVariantMap saved = plainSave(session, stick, QStringLiteral("test:18e"));
            check(saved.value("error").toString().isEmpty(), "case 18e: saved");
            for (const fs::path &record : recordsOf(stick)) {
                write(record / ".identity", "");
            }
            const QString error = undo(session).value("error").toString();
            check(error.contains(QStringLiteral("Seabass cannot recognise it as the backup that save made"))
                      && !error.contains(QStringLiteral("another backup")),
                  "case 18e: Undo says it cannot recognise the record: " + error.toStdString());
            check(stick.lines() == std::vector<int>{1, 1, 1}, "case 18e: and restores nothing");
            session->discard();
            std::cout << "case 18e (an empty identity: refused, not called another record) done\n";
        }
        // 18f. A save in two halves, the page left (its undo kept), the
        // first half's record gone, the page opened again: Undo refuses
        // rather than taking back the second half and calling it done.
        {
            const std::string TreeLine = "the tree edit\n";
            Stick stick(scratch / "eighteen-f");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-18f"), stick);
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            pulled = false;
            session->stage(std::make_unique<LineChange>(stick.files(), false, Line, QStringLiteral("test:18f-first")));
            session->stage(
                std::make_unique<LineChange>(stick.files(), false, TreeLine, QStringLiteral("test:18f-tree"), true));
            session->save();
            const QVariantMap saved = finishOne(finished);
            const std::vector<fs::path> made = recordsOf(stick);
            check(saved.value("error").toString().isEmpty() && made.size() == 2 && session->lastSaveBackups().size() == 2,
                  "case 18f: saved in two halves, a record each (" + std::to_string(made.size()) + ")");
            const QString firstId = session->lastSaveBackups().front().id;
            registry.closeSession(QStringLiteral("lib-s5-18f"));
            fs::remove_all(backupsOf(stick) / pathFromUtf8(firstId.toStdString()));
            LibraryEditSession *again = open(QStringLiteral("lib-s5-18f"), stick);
            check(again->canUndo(), "case 18f: the kept undo is offered again");
            const QString error = undo(again).value("error").toString();
            check(error.contains(QStringLiteral("Undo Last Save needs 1 of its 2 backup(s)")) && error.contains(firstId),
                  "case 18f: Undo refuses, naming the record gone: " + error.toStdString());
            check(stick.lines() == std::vector<int>{1, 1, 1} && stick.lines(TreeLine) == std::vector<int>{1, 1, 1},
                  "case 18f: and takes back neither half (lines " + said(stick.lines()) + "/ " + said(stick.lines(TreeLine))
                      + ")");
            std::cout << "case 18f (a kept undo with one record gone: refused) done\n";
        }
        // 18g. Cut off in the second half, Carry On, and the stick pulled
        // while it puts back: the note still names the first half's records
        // too, so a session opened later takes back the whole click.
        {
            const std::string TreeLine = "the tree edit\n";
            Stick stick(scratch / "eighteen-g");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-18g"), stick);
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            pulled = false;
            session->stage(std::make_unique<LineChange>(stick.files(), false, Line, QStringLiteral("test:18g-first")));
            session->stage(
                std::make_unique<LineChange>(stick.files(), true, TreeLine, QStringLiteral("test:18g-tree"), true));
            session->save();
            const QVariantMap cut = finishOne(finished);
            session->setStickPresent(false, QStringLiteral("hardware"));
            check(!cut.value("error").toString().isEmpty() && stick.lines(TreeLine) == std::vector<int>{1, 0, 0},
                  "case 18g: the second half is cut off");
            pulled = false;
            session->setStickPresent(true, QStringLiteral("hardware"));
            // The put-back's first write outside the records goes through,
            // then the stick is gone: nothing after it is written, the note
            // as the put-back left it among them.
            const std::string backupsUtf8 = pathToUtf8(backupsOf(stick));
            std::atomic<bool> wroteOne{false};
            infrastructure::setDurableStepFailureForTests(
                [&](const std::string &path, infrastructure::DurableStep) {
                    if (pulled) {
                        return EIO;
                    }
                    if (path.rfind(backupsUtf8, 0) != 0) {
                        if (wroteOne) {
                            pulled = true;
                            return EIO;
                        }
                        wroteOne = true;
                    }
                    return 0;
                });
            const QVariantMap putBack = carryOn(session);
            infrastructure::setDurableStepFailureForTests(
                [](const std::string &, infrastructure::DurableStep) { return pulled ? EIO : 0; });
            check(!putBack.value("error").toString().isEmpty() && wroteOne,
                  "case 18g: the put-back is cut off: " + putBack.value("error").toString().toStdString());
            session->setStickPresent(false, QStringLiteral("hardware"));
            session->discard();
            registry.closeSession(QStringLiteral("lib-s5-18g"));
            pulled = false;
            LibraryEditSession *later = open(QStringLiteral("lib-s5-18g-later"), stick);
            later->setStickPresent(false, QStringLiteral("hardware"));
            later->setStickPresent(true, QStringLiteral("hardware"));
            check(later->canUndo(), "case 18g: a later session takes the cut-off put-back up");
            const QVariantMap undone = undoAnsweringYes(later);
            check(undone.value("error").toString().isEmpty() && stick.asBefore(),
                  "case 18g: and Undo takes the stick back to before the whole click (lines " + said(stick.lines()) + "/ "
                      + said(stick.lines(TreeLine)) + ") " + undone.value("error").toString().toStdString());
            std::cout << "case 18g (a put-back cut off: a later session undoes the whole click) done\n";
        }
        // 18h. Carry On, and a record of the cut-off save is gone: nothing
        // is put back, and the words give one way on, which works.
        {
            const std::string TreeLine = "the tree edit\n";
            Stick stick(scratch / "eighteen-h");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-18h"), stick);
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            pulled = false;
            session->stage(std::make_unique<LineChange>(stick.files(), false, Line, QStringLiteral("test:18h-first")));
            session->stage(
                std::make_unique<LineChange>(stick.files(), true, TreeLine, QStringLiteral("test:18h-tree"), true));
            session->save();
            const QVariantMap cut = finishOne(finished);
            session->setStickPresent(false, QStringLiteral("hardware"));
            const std::vector<fs::path> made = recordsOf(stick);
            pulled = false;
            session->setStickPresent(true, QStringLiteral("hardware"));
            check(!cut.value("error").toString().isEmpty() && made.size() == 2, "case 18h: cut off in the second half");
            fs::remove_all(made.back());
            const QString error = carryOn(session).value("error").toString();
            const QString expected = QStringLiteral(
                "The backup of the save that did not finish is no longer on the stick as Seabass left it, so Seabass "
                "cannot put back what that save wrote. Save again to save your changes over it, or discard them. Your "
                "changes were not saved and are still staged.");
            check(error == expected, "case 18h: the words as the user sees them: " + error.toStdString());
            check(stick.lines(TreeLine) == std::vector<int>{1, 0, 0}, "case 18h: nothing put back");
            QSignalSpy again(session, &LibraryEditSession::saveFinished);
            session->save();
            const QVariantMap saved = finishOne(again);
            check(saved.value("error").toString().isEmpty() && session->pendingCount() == 0,
                  "case 18h: Save again saves over it: " + saved.value("error").toString().toStdString());
            std::cout << "case 18h (Carry On with a record gone: one way on, and it works) done\n";
        }
        // 18k. Carry On puts back, then the save is refused as the stick it
        // copies from is another one: "still staged" is said once.
        {
            Stick stick(scratch / "eighteen-k");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-18k"), stick);
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            pulled = false;
            CopiesFromChange::pulledOnce = false;
            session->stage(std::make_unique<CopiesFromChange>(stick));
            session->save();
            finishOne(finished);
            session->setStickPresent(false, QStringLiteral("hardware"));
            pulled = false;
            session->setStickPresent(true, QStringLiteral("hardware"));
            CopiesFromChange::pulledOnce = true;
            const QString error = carryOn(session).value("error").toString();
            check(error == QStringLiteral("The stick these tracks are copied from could not be read (another stick is in "
                                          "its place), so nothing was written and the export stays staged. Put that stick "
                                          "back or check it, then press Save again."),
                  "case 18k: said once that it stays staged: " + error.toStdString());
            check(stick.asBefore() && session->pendingCount() == 1, "case 18k: put back, the change still staged");
            session->discard();
            std::cout << "case 18k (Carry On, the stick copied from another one: said once) done\n";
        }
        // 18i. As 15h, then Discard and Undo Last Save: the cut-off save is
        // still half on the stick (its tree line in one stand-in only), and
        // Undo refuses for the record gone rather than taking back the
        // first half alone. Nothing is written.
        {
            const std::string TreeLine = "the tree edit\n";
            Stick stick(scratch / "eighteen-i");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-18i"), stick);
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            pulled = false;
            session->stage(std::make_unique<LineChange>(stick.files(), false, Line, QStringLiteral("test:18i-first")));
            session->stage(
                std::make_unique<LineChange>(stick.files(), true, TreeLine, QStringLiteral("test:18i-tree"), true));
            session->save();
            finishOne(finished);
            session->setStickPresent(false, QStringLiteral("hardware"));
            const std::vector<fs::path> made = recordsOf(stick);
            pulled = false;
            session->setStickPresent(true, QStringLiteral("hardware"));
            check(made.size() == 2, "case 18i: a record each half");
            fs::remove_all(made.back());
            const QString refused = carryOn(session).value("error").toString();
            check(refused.contains(QStringLiteral("is no longer on the stick as Seabass left it")),
                  "case 18i: Carry On refuses: " + refused.toStdString());
            session->discard();
            check(session->canUndo() && session->interruptedSave(),
                  "case 18i: the cut-off save's undo is still offered, as one that did not finish");
            const QString error = undo(session).value("error").toString();
            check(error.contains(QStringLiteral("Undo Last Save needs 1 of its 2 backup(s)"))
                      && error.contains(QStringLiteral("The offer to undo goes once your next save has finished.")),
                  "case 18i: Undo refuses for the record gone: " + error.toStdString());
            check(stick.lines() == std::vector<int>{1, 1, 1} && stick.lines(TreeLine) == std::vector<int>{1, 0, 0},
                  "case 18i: and writes nothing (lines " + said(stick.lines()) + "/ " + said(stick.lines(TreeLine)) + ")");
            std::cout << "case 18i (a record gone, Discard, Undo: refused, nothing written) done\n";
        }
        // 18j. The stick pulled just before the put-back looks at the
        // records: a pull, not a record gone. Carry On is still offered, and
        // once the stick is back it puts back and saves.
        {
            const std::string TreeLine = "the tree edit\n";
            Stick stick(scratch / "eighteen-j", Pullable::OneFolder);
            LibraryEditSession *session = open(QStringLiteral("lib-s5-18j"), stick);
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            pulled = false;
            session->stage(std::make_unique<LineChange>(stick.files(), false, Line, QStringLiteral("test:18j-first")));
            session->stage(
                std::make_unique<LineChange>(stick.files(), true, TreeLine, QStringLiteral("test:18j-tree"), true));
            session->save();
            finishOne(finished);
            session->setStickPresent(false, QStringLiteral("hardware"));
            pulled = false;
            session->setStickPresent(true, QStringLiteral("hardware"));
            const fs::path backups = backupsOf(stick);
            // Only the folder with the records goes; the save holds its
            // lock there.
            makePullable(backups);
            RestoreBackupsChange::setBeforeRecordsCheckForTesting([&] {
                pull(backups);
                RestoreBackupsChange::setBeforeRecordsCheckForTesting({});
            });
            const QString error = carryOn(session).value("error").toString();
            RestoreBackupsChange::setBeforeRecordsCheckForTesting({});
            check(error == QStringLiteral("Seabass could not first put back what the save that did not finish had "
                                          "written, because the stick was not there. Check that the stick is plugged "
                                          "in and press Carry On again, or discard your changes. Your changes were not "
                                          "saved and are still staged."),
                  "case 18j: said as a pull: " + error.toStdString());
            check(session->saveFinishesInterruptedFirst(), "case 18j: Carry On is still offered");
            putBack(backups);
            session->setStickPresent(false, QStringLiteral("hardware"));
            session->setStickPresent(true, QStringLiteral("hardware"));
            const QVariantMap summary = carryOn(session);
            check(summary.value("error").toString().isEmpty() && stick.lines() == std::vector<int>{1, 1, 1}
                      && stick.lines(TreeLine) == std::vector<int>{1, 1, 1},
                  "case 18j: back, Carry On puts back and saves (lines " + said(stick.lines()) + "/ "
                      + said(stick.lines(TreeLine)) + ") " + summary.value("error").toString().toStdString());
            std::cout << "case 18j (a pull before the records are looked at: Carry On still offered, and works) done\n";
        }
        // 18k. A second half that goes back whole: the note stops naming its
        // record before the record is removed, so a pull in between leaves
        // a record nobody needs, never a note naming one that is gone. A
        // session opened later undoes the first half.
        {
            class FailsBeforeWriting : public LineChange
            {
            public:
                using LineChange::LineChange;
                ChangeOutcome apply(SaveContext &) override
                {
                    return ChangeOutcome::failure(QStringLiteral("the test refuses this one"));
                }
            };
            const std::string TreeLine = "the tree edit\n";
            Stick stick(scratch / "eighteen-k");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-18k"), stick);
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            pulled = false;
            session->stage(std::make_unique<LineChange>(stick.files(), false, Line, QStringLiteral("test:18k-first")));
            session->stage(std::make_unique<FailsBeforeWriting>(stick.files(), false, TreeLine,
                                                                QStringLiteral("test:18k-tree"), true));
            // Each time the note is written: are all records it named
            // before still there?
            const std::string note = pathToUtf8(backupsOf(stick) / ".save-in-progress");
            int noteWrites = 0;
            bool noteNamedAGoneRecord = false;
            infrastructure::setDurableStepFailureForTests([&](const std::string &path, infrastructure::DurableStep) {
                if (path.find(".save-in-progress") != std::string::npos) {
                    ++noteWrites;
                    for (const std::string &id : infrastructure::backup::interruptedSaveRecords(pathToUtf8(backupsOf(stick)))) {
                        noteNamedAGoneRecord = noteNamedAGoneRecord || !fs::exists(backupsOf(stick) / pathFromUtf8(id));
                    }
                }
                return pulled ? EIO : 0;
            });
            session->save();
            const QVariantMap saved = finishOne(finished);
            infrastructure::setDurableStepFailureForTests(
                [](const std::string &, infrastructure::DurableStep) { return pulled ? EIO : 0; });
            check(!saved.value("error").toString().isEmpty() && stick.lines() == std::vector<int>{1, 1, 1}
                      && stick.lines(TreeLine) == std::vector<int>{0, 0, 0},
                  "case 18k: the first half saved, the second went back whole");
            check(noteWrites > 0 && !noteNamedAGoneRecord,
                  "case 18k: the note never named a record already removed (" + std::to_string(noteWrites) + " writes)");
            (void)note;
            std::cout << "case 18k (the note stops naming a record before it goes) done\n";
        }
        // 18l. The note names another save's records now (another Seabass
        // saved on this stick since), all of ours still there: Carry On puts
        // nothing back, and Undo is not offered for that save at all.
        {
            const std::string TreeLine = "the tree edit\n";
            Stick stick(scratch / "eighteen-l");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-18l"), stick);
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            pulled = false;
            session->stage(std::make_unique<LineChange>(stick.files(), false, Line, QStringLiteral("test:18l-first")));
            session->stage(
                std::make_unique<LineChange>(stick.files(), true, TreeLine, QStringLiteral("test:18l-tree"), true));
            session->save();
            finishOne(finished);
            session->setStickPresent(false, QStringLiteral("hardware"));
            const std::size_t ours = recordsOf(stick).size();
            pulled = false;
            infrastructure::backup::FilesystemBackupStore store(pathToUtf8(backupsOf(stick)));
            const auto theirs = store.backup(stick.files(), "another-save");
            check(infrastructure::backup::noteSaveInProgress(pathToUtf8(backupsOf(stick)), {theirs.id}),
                  "case 18l: another save notes its record");
            pulled = false;
            session->setStickPresent(true, QStringLiteral("hardware"));
            const QString error = carryOn(session).value("error").toString();
            check(error == QStringLiteral("Another save has changed this stick since the save that did not finish, so "
                                          "Seabass neither puts back nor undoes what that save wrote. Save again to save "
                                          "your changes, or discard them. Your changes were not saved and are still "
                                          "staged."),
                  "case 18l: the words: " + error.toStdString());
            check(ours == 2 && recordsOf(stick).size() == 3, "case 18l: all of our records are still there");
            check(!session->canUndo(), "case 18l: Undo is not offered for that save");
            check(stick.lines(TreeLine) == std::vector<int>{1, 0, 0}, "case 18l: nothing put back");
            std::cout << "case 18l (another save since: neither put back nor undone) done\n";
        }
    }

    // ---- 20-22. pulled while Carry On compares: a pull, not a note gone or a file changed ----------------
    if (runs(1, "20 21 22")) {
        const std::string Gone = "Seabass could not check what the save that did not finish had written, because the stick, "
                                 "or its backups folder, was not there. Check that the stick is plugged in and press Carry "
                                 "On again, or discard your changes. Your changes were not saved and are still staged.";
        const auto backupsOf = [](const Stick &stick) { return stick.root / "Seabass" / "backups"; };
        for (const int number : {20, 21, 22}) {
            const std::string c = "case " + std::to_string(number);
            Stick stick(scratch / ("pulled-" + std::to_string(number)), number == 21 ? Pullable::OneFolder : Pullable::Yes);
            LibraryEditSession *session = open(QStringLiteral("lib-s5-%1").arg(number), stick);
            check(pullMidSave(session, stick), c + ": the pull leaves an interrupted save");
            pulled = false;
            session->setStickPresent(true, QStringLiteral("hardware"));
            // 20: the stick, 21: only its backups folder, 22: the stick,
            // once the note has been read. The session has not heard yet.
            const fs::path goes = number == 21 ? backupsOf(stick) : stick.root;
            if (number == 21) {
                makePullable(goes);
            }
            if (number == 22) {
                LibraryEditSession::setCarryOnNoteReadForTesting([&goes] { pull(goes); });
            } else {
                pull(goes);
            }
            const QVariantMap summary = carryOn(session);
            LibraryEditSession::setCarryOnNoteReadForTesting(nullptr);
            const std::string error = summary.value("error").toString().toStdString();
            check(error == Gone, c + ": it says the stick is not there: " + error);
            check(summary.value("notes").toString().isEmpty(),
                  c + ": and nothing about another computer: " + summary.value("notes").toString().toStdString());
            check(session->pendingCount() == 1 && session->interruptedSave() && session->canUndo(),
                  c + ": the change stays staged, Carry On still offered");
            check(!fs::exists(goes), c + ": nothing made where it was");
            putBack(goes);
            check(stick.lines() == std::vector<int>{1, 0, 0}, c + ": nothing written (lines " + said(stick.lines()) + ")");
            const QVariantMap after = carryOn(session);
            check(after.value("error").toString().isEmpty() && stick.lines() == std::vector<int>{1, 1, 1},
                  c + ": with the stick back Carry On saves (lines " + said(stick.lines()) + ") "
                      + after.value("error").toString().toStdString());
            std::cout << c << " (pulled while Carry On compares) done\n";
        }
    }

    // ---- 23-24. the note cannot be read just now, or a folder is in its place ----------------------------
    // Not "changed", not another save: nothing written, and carried on once
    // it reads, or can be written, again.
    if (runs(1, "23 24")) {
        const std::string Unreadable = "Seabass could not read its note of the save that did not finish, so it cannot "
                                       "tell what that save left on the stick. Press Carry On again, or discard your "
                                       "changes. Your changes were not saved and are still staged.";
        // 24: the note counts as lost and the files decide (#602), so Carry
        // On goes on to the put-back, which cannot write its own note there.
        const std::string InTheWay = "Seabass could not first put back what the save that did not finish had written: the "
                                     "note Seabass needs to finish it, should it be cut off, could not be written to the "
                                     "stick. Nothing was changed. Check that the stick is plugged in and press Carry On "
                                     "again, or discard your changes. Your changes were not saved and are still staged.";
        for (const int number : {23, 24}) {
            const std::string c = "case " + std::to_string(number);
            Stick stick(scratch / ("note-" + std::to_string(number)));
            LibraryEditSession *session = open(QStringLiteral("lib-s5-%1").arg(number), stick);
            check(pullMidSave(session, stick), c + ": the pull leaves an interrupted save");
            pulled = false;
            const fs::path note = infrastructure::backup::interruptedSaveNote(session->stickBackupDir());
            const std::string good = read(note);
            if (number == 24) {
                fs::remove(note);
                write(note / "in the way", "x");
            } else {
                infrastructure::fileIsUnreadableForTesting() = [file = pathToUtf8(note)](const std::string &path) {
                    return path == file;
                };
            }
            session->setStickPresent(true, QStringLiteral("hardware"));
            const QVariantMap summary = carryOn(session);
            infrastructure::fileIsUnreadableForTesting() = nullptr;
            const std::string error = summary.value("error").toString().toStdString();
            std::cout << "  " << c << " said: " << error << "\n";
            check(error == (number == 24 ? InTheWay : Unreadable), c + ": it says why: " + error);
            check(session->pendingCount() == 1 && session->interruptedSave() && session->canUndo(),
                  c + ": the change stays staged, Carry On still offered");
            check(stick.lines() == std::vector<int>{1, 0, 0}, c + ": nothing written (lines " + said(stick.lines()) + ")");
            fs::remove_all(note);
            write(note, good);
            const QVariantMap after = carryOn(session);
            check(after.value("error").toString().isEmpty() && stick.lines() == std::vector<int>{1, 1, 1},
                  c + ": with the note readable Carry On saves (lines " + said(stick.lines()) + ") "
                      + after.value("error").toString().toStdString());
            std::cout << c << " (the note cannot be read) done\n";
        }
    }

    // ---- 19. Undo Last Save over work done on the stick since (#413) ---------------------------------
    // The stick was used after the save (a player, rekordbox): one of the
    // files the undo would put back no longer holds what the save left.
    // The undo refuses and writes nothing. A time alone that moved, the
    // content as the save left it, is no reason to refuse.
    if (runs(1, "19")) {
        Stick stick(scratch / "nineteen");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-nineteen"), stick);
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulled = false;
        check(session->stage(std::make_unique<LineChange>(stick.files(), false)), "case 19: a change staged");
        session->save();
        check(finishOne(finished).value("error").toString().isEmpty() && stick.lines() == std::vector<int>{1, 1, 1},
              "case 19: saved");
        const std::string player = "a play written by a player\n";
        write(stick.standIns[2], read(stick.standIns[2]) + player);
        const QString error = undo(session).value("error").toString();
        check(error == QStringLiteral("Undo Last Save did not restore anything: the Engine library on USB Stick S5 has "
                                      "changed since that save, and undoing would throw that away. Playing from the "
                                      "stick in a player changes its library too. If you have a full backup of this "
                                      "stick from before the save, you can restore it in Manage Backups."),
              "case 19: Undo refuses over the newer work on the stick: " + error.toStdString());
        check(!session->canUndo(), "case 19: and is no longer offered");
        check(stick.lines(player) == std::vector<int>{0, 0, 1} && stick.lines() == std::vector<int>{1, 1, 1},
              "case 19: and restores nothing (lines " + said(stick.lines()) + "/ " + said(stick.lines(player)) + ")");
        std::cout << "case 19 (Undo over newer work on the stick: refused, nothing restored) done\n";
    }
    if (runs(1, "19b")) {
        Stick stick(scratch / "nineteen-b");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-nineteen-b"), stick);
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulled = false;
        check(session->stage(std::make_unique<LineChange>(stick.files(), false)), "case 19b: a change staged");
        session->save();
        check(finishOne(finished).value("error").toString().isEmpty(), "case 19b: saved");
        fs::last_write_time(stick.standIns[0], fs::file_time_type::clock::now() - std::chrono::hours(24 * 365 * 9));
        const QString error = undo(session).value("error").toString();
        check(error.isEmpty() && stick.asBefore(),
              "case 19b: only a time moved: Undo goes through " + error.toStdString());
        std::cout << "case 19b (only a file time moved: Undo goes through) done\n";
    }
    // 19c-f: what else the check sees, and what it leaves alone.
    if (runs(1, "19c 19d 19e 19f 19g 19h 19k 19l 19m 19p")) {
        const auto savedOn = [&](const char *name, std::vector<std::string> creates = {}) {
            auto stick = std::make_unique<Stick>(scratch / name);
            LibraryEditSession *session = open(QStringLiteral("lib-s5-") + QString::fromLatin1(name), *stick);
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            pulled = false;
            session->stage(std::make_unique<LineChange>(stick->files(), false, Line, QStringLiteral("test:line"), false,
                                                        std::move(creates)));
            session->save();
            check(finishOne(finished).value("error").toString().isEmpty(), std::string(name) + ": saved");
            return std::make_pair(std::move(stick), session);
        };
        // 19c. A file the undo does not touch (the player's history beside
        // the library) changed: undone all the same.
        {
            auto [stick, session] = savedOn("nineteen-c");
            write(stick->engine / "Database2" / "stand-in-history", "a play written by a player\n");
            const QString error = undo(session).value("error").toString();
            check(error.isEmpty() && stick->asBefore(), "case 19c: a file the undo does not touch: undone " + error.toStdString());
            std::cout << "case 19c (a file the undo does not touch changed: undone) done\n";
        }
        // 19d. A -wal with content appeared beside a file the undo puts
        // back: refused, nothing restored.
        {
            auto [stick, session] = savedOn("nineteen-d");
            fs::path wal = stick->standIns[2];
            wal += "-wal";
            write(wal, "frames a player committed\n");
            const QString error = undo(session).value("error").toString();
            check(error.contains(QStringLiteral("the Engine library on USB Stick S5 has changed since that save")),
                  "case 19d: a -wal with content: refused: " + error.toStdString());
            check(stick->lines() == std::vector<int>{1, 1, 1} && !session->canUndo(),
                  "case 19d: nothing restored, the offer goes");
            std::cout << "case 19d (a -wal with content appeared: refused) done\n";
        }
        // 19e. A file the save created, which the undo would remove,
        // changed since: refused.
        {
            const fs::path made = scratch / "nineteen-e" / "PIONEER" / "rekordbox" / "made-by-save";
            auto [stick, session] = savedOn("nineteen-e", {pathToUtf8(made)});
            write(made, "rewritten by rekordbox\n");
            const QString error = undo(session).value("error").toString();
            check(error.contains(QStringLiteral("the rekordbox library on USB Stick S5 has changed since that save")),
                  "case 19e: a file the undo would remove changed: refused: " + error.toStdString());
            check(fs::exists(made) && stick->lines() == std::vector<int>{1, 1, 1}, "case 19e: nothing restored or removed");
            std::cout << "case 19e (a file the undo would remove changed: refused) done\n";
        }
        // 19f. A file that cannot be read: refused with its own words,
        // nothing written, the offer stays; readable again, Undo goes.
        {
            auto [stick, session] = savedOn("nineteen-f");
            const std::string held = pathToUtf8(stick->standIns[1]);
            infrastructure::fileIsUnreadableForTesting() = [held](const std::string &path) { return path == held; };
            const QString error = undo(session).value("error").toString();
            infrastructure::fileIsUnreadableForTesting() = nullptr;
            check(error == QStringLiteral("Undo Last Save did not restore anything: Seabass could not read the rekordbox "
                                          "library on USB Stick S5 to check that nothing was written to it since that "
                                          "save. Close any program that may have it open, then press Undo Last Save "
                                          "again. A damaged file may stay unreadable: if you have a full backup of this "
                                          "stick from before the save, you can restore it in Manage Backups."),
                  "case 19f: the words: " + error.toStdString());
            check(stick->lines() == std::vector<int>{1, 1, 1} && session->canUndo(), "case 19f: nothing written, the offer stays");
            const QString again = undo(session).value("error").toString();
            check(again.isEmpty() && stick->asBefore(), "case 19f: readable again, undone " + again.toStdString());
            std::cout << "case 19f (a file that cannot be read: refused, offer kept) done\n";
        }
        // 19g. A finished save's file with no fingerprint (one that could
        //      not be taken): refused as "cannot tell", nothing restored.
        {
            auto [stick, session] = savedOn("nineteen-g");
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->stage(std::make_unique<RestoreBackupsChange>(session->lastSaveBackups(), UndoFingerprints{},
                                                                  QStringLiteral("USB Stick S5")));
            session->save();
            const QString error = finishOne(finished).value("error").toString();
            check(error.startsWith(QStringLiteral("Undo Last Save did not restore anything: Seabass cannot tell whether "))
                      && error.contains(QStringLiteral("so it puts nothing back over them")),
                  "case 19g: no fingerprint: cannot tell: " + error.toStdString());
            check(stick->lines() == std::vector<int>{1, 1, 1}, "case 19g: nothing restored");
            std::cout << "case 19g (no fingerprint on a finished save: refused) done\n";
        }
        // 19p. Seabass's own notes changed too: one thing, said last,
        //      never by their file names.
        for (const std::string part : {"notes", "all", "song", "unreadable", "cannot tell"}) {
            const std::string what = "case 19p, " + part;
            Stick stick(scratch / "nineteen-p");
            const fs::path own = stick.root / "Seabass";
            const std::vector<fs::path> notes{own / "analysis.tsv.gz",
                                              own / "cue-origins" / "f218280f9f29984432d8933494a734c8.seabass.tsv"};
            const fs::path song = stick.root / "Contents" / "song.mp3";
            std::vector<std::string> names;
            for (const fs::path &file : {notes[0], notes[1], song}) {
                write(file, Before);
                names.push_back(pathToUtf8(file));
            }
            for (const std::string &file : stick.files()) {
                names.push_back(file);
            }
            LibraryEditSession *session = open(QStringLiteral("lib-s5-nineteen-p-") + QString::fromStdString(part), stick);
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            pulled = false;
            session->stage(std::make_unique<LineChange>(names, false));
            session->save();
            check(finishOne(finished).value("error").toString().isEmpty(), what + ": saved");
            QString said;
            const QString hint = QStringLiteral("If you have a full backup of this stick from before the save, you can "
                                                "restore it in Manage Backups.");
            const QString start = QStringLiteral("Undo Last Save did not restore anything: ");
            QString expected;
            if (part == "cannot tell") {
                session->stage(std::make_unique<RestoreBackupsChange>(session->lastSaveBackups(), UndoFingerprints{},
                                                                      QStringLiteral("USB Stick S5")));
                session->save();
                said = finishOne(finished).value("error").toString();
                expected = start + QStringLiteral("Seabass cannot tell whether the rekordbox and Engine libraries, the file "
                                                  "Contents/song.mp3 and Seabass's own notes on USB Stick S5 changed since "
                                                  "that save, so it puts nothing back over them. ") + hint;
            } else if (part == "unreadable") {
                infrastructure::fileIsUnreadableForTesting() = [own = pathToUtf8(own)](const std::string &path) {
                    return path.rfind(own, 0) == 0 && path.find("backups") == std::string::npos;
                };
                said = undo(session).value("error").toString();
                infrastructure::fileIsUnreadableForTesting() = nullptr;
                expected = start + QStringLiteral("Seabass could not read Seabass's own notes on USB Stick S5 to check that "
                                                  "nothing was written to them since that save. Close any program that may "
                                                  "have them open, then press Undo Last Save again. A damaged file may "
                                                  "stay unreadable: if you have a full backup of this stick from before "
                                                  "the save, you can restore it in Manage Backups.");
            } else {
                std::vector<fs::path> changed = notes;
                QString things = QStringLiteral("Seabass's own notes");
                if (part == "all") {
                    changed.insert(changed.end(), stick.standIns.begin(), stick.standIns.end());
                    things = QStringLiteral("the rekordbox and Engine libraries and Seabass's own notes");
                } else if (part == "song") {
                    changed.push_back(song);
                    things = QStringLiteral("the file Contents/song.mp3 and Seabass's own notes");
                }
                for (const fs::path &file : changed) {
                    write(file, read(file) + "changed since\n");
                }
                said = undo(session).value("error").toString();
                expected = start + things
                    + QStringLiteral(" on USB Stick S5 have changed since that save, and undoing would throw that away. "
                                     "Playing from the stick in a player changes its library too. ") + hint;
            }
            check(said == expected, what + ": the words: " + said.toStdString());
            check(stick.lines() == std::vector<int>{1, 1, 1}, what + ": nothing restored");
        }
        std::cout << "case 19p (Seabass's own notes in a refusal: one thing, said last) done\n";
        // 19k. A file the system will not answer for (a link to itself in
        //      its place: ELOOP, not "not found"): refused as unreadable,
        //      nothing written, the offer stays; put right, Undo goes.
        if (sticksHoldNoLinks) {
            std::cout << "case 19k (a file that does not answer) NOT CHECKED here: this disk holds no links\n";
        } else {
            auto [stick, session] = savedOn("nineteen-k");
            const fs::path file = stick->standIns[1];
            const std::string saved = read(file);
            fs::remove(file);
            fs::create_symlink(file.filename(), file);
            const QString error = undo(session).value("error").toString();
            fs::remove(file);
            write(file, saved);
            check(error.startsWith(QStringLiteral("Undo Last Save did not restore anything: Seabass could not read the "
                                                  "rekordbox library on USB Stick S5")),
                  "case 19k: a file that does not answer: unreadable: " + error.toStdString());
            check(session->canUndo() && stick->lines() == std::vector<int>{1, 1, 1},
                  "case 19k: nothing written, the offer stays");
            const QString again = undo(session).value("error").toString();
            check(again.isEmpty() && stick->asBefore(), "case 19k: put right, undone " + again.toStdString());
            std::cout << "case 19k (a file that does not answer: unreadable, offer kept) done\n";
        }
        // 19l. A second save in the same session: its fingerprints replace
        //      the first's, and Undo Last Save takes back the second.
        {
            auto [stick, session] = savedOn("nineteen-l");
            const std::string Second = "the second save\n";
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->stage(std::make_unique<LineChange>(stick->files(), false, Second, QStringLiteral("test:second")));
            session->save();
            check(finishOne(finished).value("error").toString().isEmpty(), "case 19l: saved again");
            const QString error = undo(session).value("error").toString();
            check(error.isEmpty() && stick->lines() == std::vector<int>{1, 1, 1}
                      && stick->lines(Second) == std::vector<int>{0, 0, 0},
                  "case 19l: the second save undone " + error.toStdString());
            std::cout << "case 19l (a second save in the session: undone) done\n";
        }
        // 19m. The words for one song Engine keeps, whose name holds "and":
        //      the file by its place, and "has".
        {
            const fs::path song = scratch / "nineteen-m" / "Engine Library" / "Music" / "Above and Beyond.mp3";
            auto [stick, session] = savedOn("nineteen-m", {pathToUtf8(song)});
            write(song, "retagged by a player\n");
            const QString error = undo(session).value("error").toString();
            check(error.startsWith(QStringLiteral("Undo Last Save did not restore anything: the file Engine "
                                                  "Library/Music/Above and Beyond.mp3 on USB Stick S5 has changed")),
                  "case 19m: the words: " + error.toStdString());
            std::cout << "case 19m (one song, \"and\" in its name: the words) done\n";
        }
        // 19i/19j. A later save that failed and went back whole put the
        //      database back with the bytes the last save left, under a new
        //      time. Undo Last Save of that save still undoes (19i), unless
        //      a player wrote the database before the failed save (19j).
        // 19n: the failed save wrote the database in two changes, the
        //      second failed: its own rollback, then the whole save's.
        // 19o: the failed save left the database's bytes as they were
        //      under a new time: its rollback finds them back.
        for (const char variant : {'i', 'j', 'n', 'o'}) {
            const bool playerWrote = variant == 'j';
            const bool twoChanges = variant == 'n';
            const bool touchOnly = variant == 'o';
            const std::string nameText = std::string("nineteen-") + variant;
            const char *name = nameText.c_str();
            const std::string what = std::string("case 19") + variant;
            Stick stick(scratch / name);
            const fs::path db = stick.engine / "Database2" / "m.db";
            check(runSql(db, "PRAGMA journal_mode=DELETE; CREATE TABLE t (x TEXT); INSERT INTO t VALUES ('before')"),
                  what + ": a database made");
            const std::string beforeSave = read(db);
            LibraryEditSession *session = open(QStringLiteral("lib-s5-") + QString::fromLatin1(name), stick);
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            pulled = false;
            session->stage(std::make_unique<DatabaseChange>(db, "the save", false));
            session->save();
            check(finishOne(finished).value("error").toString().isEmpty(), what + ": saved");
            if (playerWrote) {
                check(runSql(db, "INSERT INTO t VALUES ('a play')"), what + ": a player wrote");
            }
            const std::string leftBefore = read(db);
            // The put-back's time then lies past FAT's two seconds.
            std::this_thread::sleep_for(std::chrono::milliseconds(2500));
            if (twoChanges) {
                session->stage(std::make_unique<DatabaseChange>(db, "the first change of the failed save", false));
            }
            auto failing = std::make_unique<DatabaseChange>(db, "the failed save", true);
            failing->touchOnly = touchOnly;
            session->stage(std::move(failing));
            session->save();
            const QString failed = finishOne(finished).value("error").toString();
            check(failed.contains(QStringLiteral("the second save failed on purpose")) && read(db) == leftBefore
                      && session->canUndo() && !session->interruptedSave(),
                  what + ": the second save failed and went back whole: " + failed.toStdString());
            session->discard();
            const QString error = undo(session).value("error").toString();
            if (!playerWrote) {
                check(error.isEmpty() && read(db) == beforeSave, what + ": undone: " + error.toStdString());
            } else {
                check(error.contains(QStringLiteral("has changed since that save")) && read(db) == leftBefore,
                      what + ": the player's write: refused, nothing restored: " + error.toStdString());
            }
            std::cout << what
                      << (playerWrote  ? " (a player wrote, a later save failed: refused)"
                          : twoChanges ? " (a later save of two changes failed and went back whole: undone)"
                          : touchOnly  ? " (a later save failed, its rollback found the bytes back: undone)"
                                       : " (a later save failed and went back whole: undone)")
                      << " done\n";
        }
        // 19h. Cancel while the press compares the stick: nothing restored,
        //      the offer stays, and the next press undoes.
        {
            auto [stick, session] = savedOn("nineteen-h");
            std::atomic<bool> entered{false};
            std::atomic<bool> go{false};
            RestoreBackupsChange::setBeforeRecordsCheckForTesting([&] {
                entered = true;
                holdUntil("case 19h's look at the stick before the undo", [&] { return go.load(); });
            });
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->undoLastSave();
            check(waitUntil([&] { return entered.load(); }), "case 19h: the undo looks at the stick first");
            session->cancelWrite();
            go = true;
            const QVariantMap result = finishOne(finished);
            RestoreBackupsChange::setBeforeRecordsCheckForTesting({});
            const QString error = result.value("error").toString();
            check(entered && error.startsWith(QStringLiteral("Undo Last Save was cancelled while it checked the stick")),
                  "case 19h: cancelled while it compared: " + error.toStdString());
            check(stick->lines() == std::vector<int>{1, 1, 1} && session->canUndo(),
                  "case 19h: nothing restored, the offer stays");
            const QString again = undo(session).value("error").toString();
            check(again.isEmpty() && stick->asBefore(), "case 19h: pressed again, undone " + again.toStdString());
            std::cout << "case 19h (cancel while the press compares: offer kept) done\n";
        }
    }

    // 27. What the end of a save reads back for Undo Last Save, counted:
    //     100 imported songs and 3000 analysis files, none of them a
    //     database, are fingerprinted from what was written, so nothing.
    //     The press reads each analysis file whole and the first and last
    //     MB of each song, or all of it where its time is one a stick
    //     rounded. Sizes from SEABASS_UNDO_COST_SONG_KB and
    //     SEABASS_UNDO_COST_ANALYSIS_KB, for a measurement.
    if (runs(1, "27")) {
        const auto sizeFrom = [](const char *name, std::size_t fallback) {
            const char *value = std::getenv(name);
            return value ? static_cast<std::size_t>(std::stoul(value)) * 1024 : fallback;
        };
        const std::size_t songBytes = sizeFrom("SEABASS_UNDO_COST_SONG_KB", 2560 * 1024);
        const std::size_t analysisBytes = sizeFrom("SEABASS_UNDO_COST_ANALYSIS_KB", 8 * 1024);
        const int songs = 100;
        const int analyses = 3000;
        auto stick = std::make_unique<Stick>(scratch / "twenty-one");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-twenty-one"), *stick);
        const fs::path sources = scratch / "twenty-one-sources";
        fs::remove_all(sources);
        fs::create_directories(sources);
        std::vector<std::pair<fs::path, fs::path>> audio;
        std::string bytes(songBytes, '\0');
        std::uint32_t seed = 413;
        for (int i = 0; i < songs; ++i) {
            for (char &c : bytes) {
                seed = seed * 1664525u + 1013904223u;
                c = static_cast<char>(seed >> 24);
            }
            const fs::path source = sources / ("song " + std::to_string(i) + ".mp3");
            write(source, bytes);
            audio.emplace_back(source, stick->root / "Contents" / "Bulk" / ("song " + std::to_string(i) + ".mp3"));
        }
        std::vector<fs::path> analysis;
        for (int i = 0; i < analyses; ++i) {
            const std::string folder = std::to_string(10000000 + i);
            analysis.push_back(stick->pioneer / "USBANLZ" / "P001" / folder
                               / (i % 3 == 0 ? "ANLZ0000.DAT" : i % 3 == 1 ? "ANLZ0000.EXT" : "ANLZ0000.2EX"));
        }
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulled = false;
        // By a clock an hour on, so no time is too new to tell a write on
        // any disk; 27a has them so.
        const StoppedClock clock(fs::file_time_type::clock::now() + std::chrono::hours(1));
        session->stage(std::make_unique<BulkChange>(audio, analysis, std::string(analysisBytes, 'a'), stick->files()));
        const std::uint64_t beforeSave = infrastructure::undoFingerprintBytesRead();
        QElapsedTimer saving;
        saving.start();
        session->save();
        const QVariantMap saved = finishOne(finished);
        const qint64 saveMs = saving.elapsed();
        const std::uint64_t readAtSave = infrastructure::undoFingerprintBytesRead() - beforeSave;
        check(saved.value("error").toString().isEmpty(), "case 27: saved: " + saved.value("error").toString().toStdString());
        check(readAtSave == 0, "case 27: nothing read back at the end of the save (" + std::to_string(readAtSave) + " bytes)");
        // A song whose time the file system rounded is read whole too.
        const auto rounded = std::count_if(audio.begin(), audio.end(), [](const auto &one) { return roundedTime(one.second); });
        const std::uint64_t beforeUndo = infrastructure::undoFingerprintBytesRead();
        QElapsedTimer undoing;
        undoing.start();
        const QString error = undo(session).value("error").toString();
        const qint64 undoMs = undoing.elapsed();
        const std::uint64_t readAtPress = infrastructure::undoFingerprintBytesRead() - beforeUndo;
        std::uint64_t analysisRead = 0;
        for (const auto &file : analysis) {
            analysisRead += analysisBytes + pathToUtf8(file).size();
        }
        const std::uint64_t standInsRead = 3 * (Before.size() + Line.size());
        const std::uint64_t expected = songs * 2 * infrastructure::UndoEndsBytes + rounded * songBytes + analysisRead + standInsRead;
        check(error.isEmpty() && stick->asBefore(), "case 27: undone " + error.toStdString());
        check(readAtPress == expected, "case 27: the press reads the songs' ends and the analysis whole ("
                                           + std::to_string(readAtPress) + " of " + std::to_string(expected) + ")");
        check(!fs::exists(audio.front().second) && !fs::exists(analysis.front()), "case 27: the new files are gone");
        std::cout << "  " << songs << " songs of " << songBytes << " bytes, " << analyses << " analysis files of "
                  << analysisBytes << ": save " << saveMs << " ms, read back at its end " << readAtSave
                  << " bytes; undo " << undoMs << " ms, read at the press " << readAtPress << " bytes\n";
        fs::remove_all(sources);
        fs::remove_all(stick->root);
        std::cout << "case 27 (nothing read back at the end of a large save) done\n";
    }
    // 27a. The same right as the files are written, a small one: where the
    //      disk's times are too coarse to tell another write (FAT, exFAT),
    //      the save reads the small stand-ins again (#492), but no song and
    //      no analysis file.
    if (runs(1, "27a")) {
        Stick stick(scratch / "twenty-one-a");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-twenty-one-a"), stick);
        const std::size_t analysisBytes = 8 * 1024;
        const fs::path source = scratch / "twenty-one-a-song.mp3";
        write(source, std::string(3 * infrastructure::UndoEndsBytes, 's'));
        const std::vector<std::pair<fs::path, fs::path>> audio{{source, stick.root / "Contents" / "song.mp3"}};
        const std::vector<fs::path> analysis{stick.pioneer / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.DAT"};
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulled = false;
        session->stage(std::make_unique<BulkChange>(audio, analysis, std::string(analysisBytes, 'a'), stick.files()));
        std::uint64_t readAtSave = 0;
        {
            const StoppedClock clock(fs::file_time_type::clock::now());
            const std::uint64_t before = infrastructure::undoFingerprintBytesRead();
            session->save();
            const QString error = finishOne(finished).value("error").toString();
            readAtSave = infrastructure::undoFingerprintBytesRead() - before;
            check(error.isEmpty(), "case 27a: saved: " + error.toStdString());
        }
        check(readAtSave < analysisBytes, "case 27a: no song and no analysis file read back ("
                                              + std::to_string(readAtSave) + " bytes)");
        const QString error = undo(session).value("error").toString();
        check(error.isEmpty() && stick.asBefore() && !fs::exists(audio.front().second),
              "case 27a: undone " + error.toStdString());
        std::cout << "case 27a (the end of a save, the files just written: " << readAtSave << " bytes read back) done\n";
    }
    // 27b. A song's tag rewritten since, its time put back as it was:
    //      its last MB tells, refused.
    if (runs(1, "27b")) {
        auto stick = std::make_unique<Stick>(scratch / "twenty-one-b");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-twenty-one-b"), *stick);
        const fs::path source = scratch / "twenty-one-b-song.mp3";
        write(source, std::string(3u << 20, 's'));
        const fs::path song = stick->root / "Contents" / "song.mp3";
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulled = false;
        session->stage(std::make_unique<BulkChange>(std::vector<std::pair<fs::path, fs::path>>{{source, song}},
                                                    std::vector<fs::path>{}, std::string(), stick->files()));
        session->save();
        check(finishOne(finished).value("error").toString().isEmpty(), "case 27b: saved");
        const auto at = fs::last_write_time(song);
        {
            std::fstream tag(song, std::ios::in | std::ios::out | std::ios::binary);
            tag.seekp(-10, std::ios::end);
            tag.write("TAGGED....", 10);
        }
        fs::last_write_time(song, at);
        const QString error = undo(session).value("error").toString();
        check(error.contains(QStringLiteral("the file Contents/song.mp3 on USB Stick S5 has changed since that save")),
              "case 27b: a rewritten tag refuses: " + error.toStdString());
        check(fs::exists(song) && stick->lines() == std::vector<int>{1, 1, 1}, "case 27b: nothing restored");
        fs::remove(source);
        std::cout << "case 27b (a song's tag rewritten: refused) done\n";
    }
    // 27c. A song a player changed in the middle (same size, same first
    //      and last MB) and dated a whole quarter hour later; a later save
    //      then wrote it, failed and put it back. Its time is not taken
    //      over by the zone rule: the whole hash decides, and refuses.
    if (runs(1, "27c")) {
        auto stick = std::make_unique<Stick>(scratch / "twenty-one-c");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-twenty-one-c"), *stick);
        const fs::path source = scratch / "twenty-one-c-song.mp3";
        write(source, std::string(3u << 20, 's'));
        const fs::path song = stick->root / "Contents" / "zone.mp3";
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulled = false;
        session->stage(std::make_unique<BulkChange>(std::vector<std::pair<fs::path, fs::path>>{{source, song}},
                                                    std::vector<fs::path>{}, std::string(), stick->files()));
        session->save();
        check(finishOne(finished).value("error").toString().isEmpty(), "case 27c: saved");
        const auto at = fs::last_write_time(song);
        {
            std::fstream middle(song, std::ios::in | std::ios::out | std::ios::binary);
            middle.seekp(std::streamoff(3u << 19));
            middle.write("MOVED CUE", 9);
        }
        fs::last_write_time(song, at + std::chrono::minutes(15));
        const std::string players = read(song);
        session->stage(std::make_unique<RewriteAndFailChange>(song));
        session->save();
        const QString failed = finishOne(finished).value("error").toString();
        check(failed.contains(QStringLiteral("the second save failed on purpose")) && read(song) == players
                  && session->canUndo(),
              "case 27c: the later save failed and went back whole: " + failed.toStdString());
        session->discard();
        const QString error = undo(session).value("error").toString();
        check(error.contains(QStringLiteral("the file Contents/zone.mp3 on USB Stick S5 has changed since that save"))
                  && read(song) == players,
              "case 27c: the player's change refuses: " + error.toStdString());
        fs::remove(source);
        std::cout << "case 27c (a song changed in the middle, a quarter hour later, put back: refused) done\n";
    }

    // ---- 28. Undo Last Save after Carry On, halves with other files (#413) ----------------------------
    // The first half writes a file of its own and the database; the second
    // half the database again and a file of its own, and is cut off after
    // the database. Carry On puts the second half's files back and saves
    // it again. Undo Last Save then takes the stick back to before the
    // click: the first half's fingerprints survive the put-back (22), the
    // database as the resumed save wrote it again counts (22b), and a file
    // only the first half wrote, changed while the stick was out, refuses
    // (22c).
    // 28d: the same as 28c, with an edit staged since that writes that
    // file again in Carry On's save: compared before it is written, it
    // stays refused (#413).
    // 28e: the same as 28c, with Undo Last Save pressed instead of Carry
    // On: the first half's file is compared too, and asked about.
    // 28f: the same as 28d, with Carry On's save cut off as it is about to
    // write that file: the undo asks, saying the file changed.
    // 28g: the same as 28d, the file unreadable as Carry On's save checks
    // it before writing it: unknown for good, so Undo refuses as "cannot
    // tell" and keeps the offer.
    // 28h: the same as 28g, Carry On's save cut off after it wrote the
    // file: the undo asks; what that save wrote does not prove it.
    for (const char *variant : {"28", "28b", "28c", "28d", "28e", "28f", "28g", "28h"}) {
        if (!runs(2, variant)) {
            continue;
        }
        const std::string what = std::string("case ") + variant;
        const bool rowAgain = std::string(variant) == "28b";
        const bool resumedCutOff = std::string(variant) == "28f";
        const bool unknownFirst = std::string(variant) == "28g" || std::string(variant) == "28h";
        const bool cutAfterUnknown = std::string(variant) == "28h";
        const bool editAgain = std::string(variant) == "28d" || resumedCutOff || unknownFirst;
        const bool undoInstead = std::string(variant) == "28e";
        const bool playerWrote = std::string(variant) == "28c" || editAgain || undoInstead;
        Stick stick(scratch / (std::string("twenty-two-") + variant),
                    resumedCutOff || cutAfterUnknown ? Pullable::Yes : Pullable::No);
        const fs::path db = stick.engine / "Database2" / "m.db";
        check(runSql(db, "PRAGMA journal_mode=DELETE; CREATE TABLE t (x TEXT); INSERT INTO t VALUES ('before')"),
              what + ": a database made");
        const std::string dbBefore = read(db);
        const fs::path own = stick.pioneer / "rekordbox" / "first-half-only";
        write(own, Before);
        LibraryEditSession *session = open(QStringLiteral("lib-s5-22-") + QString::fromLatin1(variant), stick);
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulled = false;
        session->stage(std::make_unique<HalfChange>(QStringLiteral("test:28-first"), false, db,
                                                    std::vector<std::string>{pathToUtf8(own)}, false, false));
        session->stage(std::make_unique<HalfChange>(QStringLiteral("test:28-second"), true, db,
                                                    std::vector<std::string>{pathToUtf8(stick.standIns[0])}, true,
                                                    rowAgain));
        session->save();
        const QVariantMap cut = finishOne(finished);
        session->setStickPresent(false, QStringLiteral("hardware"));
        check(!cut.value("error").toString().isEmpty() && session->interruptedSave() && read(own) == Before + Line,
              what + ": the first half is in, the second cut off");
        if (playerWrote) {
            write(own, Before + Line + "a play written by a player\n");
        }
        if (unknownFirst) {
            // Not a moment ago: on FAT the save would read all of it for its
            // time as well (#492), and only the look below is to read it.
            fs::last_write_time(own, fs::file_time_type::clock::now() - std::chrono::seconds(10));
        }
        pulled = false;
        // The put-back's time then lies past FAT's two seconds.
        std::this_thread::sleep_for(std::chrono::milliseconds(2500));
        session->setStickPresent(true, QStringLiteral("hardware"));
        if (undoInstead) {
            session->discard();
            const QString error = undo(session).value("undoQuestion").toString();
            check(error.startsWith(CannotTell) && error.contains(QStringLiteral("the rekordbox library"))
                      && read(own).find("a play written by a player\n") != std::string::npos && session->canUndo(),
                  what + ": Undo instead of Carry On: the first half's file changed: asked, nothing written: "
                      + error.toStdString());
            session->declineUndoQuestion();
            std::cout << what << " (Undo instead of Carry On: the first half's file changed: asked) done\n";
            continue;
        }
        const std::string Again = "an edit staged since\n";
        const auto saveAsked = std::make_shared<std::atomic<bool>>(false);
        if (editAgain) {
            check(session->stage(std::make_unique<LineChangeSayingWhenAsked>(
                      std::vector<std::string>{pathToUtf8(own)}, Again, QStringLiteral("test:28-again"),
                      [saveAsked] { *saveAsked = true; })),
                  what + ": an edit of that file staged");
        }
        if (unknownFirst) {
            if (cutAfterUnknown) {
                check(session->stage(std::make_unique<LineChange>(
                          std::vector<std::string>{pathToUtf8(stick.standIns[1])}, false, Line, QStringLiteral("test:28-later"))),
                      what + ": a later edit staged");
            }
            // Unreadable once, as Carry On's save checks it before writing
            // it. Not told by how many looks came before: it is the first
            // after the save asked what it will write that read all of the
            // file (Carry On's own check comes before that, and the backup
            // looks at its size, time and first bytes).
            // With 28h the stick goes as the later edit begins to write.
            const std::string held = pathToUtf8(own);
            const std::uint64_t all = fs::file_size(own);
            const auto readSoFar = std::make_shared<std::uint64_t>(infrastructure::undoFingerprintBytesRead());
            const auto refused = std::make_shared<int>(0);
            *saveAsked = false;
            infrastructure::fileIsUnreadableForTesting() = [=](const std::string &path) {
                const std::uint64_t now = infrastructure::undoFingerprintBytesRead();
                const std::uint64_t justRead = now - std::exchange(*readSoFar, now);
                if (path != held || !*saveAsked || *refused > 0 || justRead != all) {
                    return false;
                }
                ++*refused;
                return true;
            };
            const fs::path root = stick.root;
            infrastructure::setDurableStepFailureForTests(
                [root, cutAfterUnknown](const std::string &path, infrastructure::DurableStep step) {
                    if (cutAfterUnknown && !pulled && step == infrastructure::DurableStep::Write
                        && path.find("stand-in-onelibrary") != std::string::npos
                        && path.find("/Seabass/") == std::string::npos) {
                        pull(root);
                        pulled = true;
                    }
                    return pulled ? EIO : 0;
                });
            const QString carried = carryOn(session).value("error").toString();
            infrastructure::fileIsUnreadableForTesting() = nullptr;
            check(*refused == 1, what + ": the save's look before it writes the file was refused");
            infrastructure::setDurableStepFailureForTests(
                [](const std::string &, infrastructure::DurableStep) { return pulled ? EIO : 0; });
            const std::string ownNow = read(own);
            if (!cutAfterUnknown) {
                check(carried.isEmpty() && !session->interruptedSave() && ownNow.find(Again) != std::string::npos,
                      what + ": Carry On's save finished: " + carried.toStdString());
                const QVariantMap undone = undo(session);
                const QString error = undone.value("error").toString();
                check(undone.value("undoQuestion").toString().isEmpty()
                          && error.contains(QStringLiteral("the rekordbox library")) && read(own) == ownNow
                          && session->canUndo(),
                      what + ": refused as cannot tell, the offer kept: " + error.toStdString());
            } else {
                session->setStickPresent(false, QStringLiteral("hardware"));
                putBack(root);
                pulled = false;
                session->setStickPresent(true, QStringLiteral("hardware"));
                session->discard();
                const std::string ownBack = read(own);
                check(!carried.isEmpty() && session->interruptedSave() && ownBack.find(Again) != std::string::npos,
                      what + ": Carry On's save cut off after it wrote the file: " + carried.toStdString());
                const QVariantMap asked = undo(session);
                const QString question = asked.value("undoQuestion").toString();
                check(question.startsWith(CannotTell) && question.contains(QStringLiteral("the rekordbox library"))
                          && read(own) == ownBack,
                      what + ": asked about the file: " + question.toStdString() + " / "
                          + asked.value("error").toString().toStdString());
                session->declineUndoQuestion();
            }
            std::cout << what << " (a file Carry On's save could not read before writing it: unknown for good) done\n";
            continue;
        }
        if (resumedCutOff) {
            // Pulled as the edit staged since begins to write the file:
            // the stick's folder goes.
            const fs::path root = stick.root;
            infrastructure::setDurableStepFailureForTests([root](const std::string &path, infrastructure::DurableStep step) {
                if (!pulled && step == infrastructure::DurableStep::Write && path.find("first-half-only") != std::string::npos
                    && path.find("/Seabass/") == std::string::npos) {
                    pull(root);
                    pulled = true;
                }
                return pulled ? EIO : 0;
            });
            const QString carried = carryOn(session).value("error").toString();
            infrastructure::setDurableStepFailureForTests(
                [](const std::string &, infrastructure::DurableStep) { return pulled ? EIO : 0; });
            session->setStickPresent(false, QStringLiteral("hardware"));
            putBack(root);
            pulled = false;
            session->setStickPresent(true, QStringLiteral("hardware"));
            session->discard();
            const std::string ownNow = read(own);
            check(!carried.isEmpty() && session->interruptedSave() && session->canUndo()
                      && ownNow.find("a play written by a player\n") != std::string::npos,
                  what + ": Carry On's save cut off before it wrote the file: " + carried.toStdString());
            const QVariantMap asked = undo(session);
            const QString question = asked.value("undoQuestion").toString();
            check(question.startsWith(QStringLiteral("The rekordbox library was changed after the interrupted save, by a "
                                                     "player or another program.\n\n"))
                      && read(own) == ownNow,
                  what + ": the undo asks, saying the file changed: " + question.toStdString() + " / "
                      + asked.value("error").toString().toStdString());
            session->declineUndoQuestion();
            check(read(own) == ownNow && session->canUndo(), what + ": no: nothing written, the offer stays");
            std::cout << what << " (Carry On's save cut off, a file changed since: asked, saying so) done\n";
            continue;
        }
        const QString carried = carryOn(session).value("error").toString();
        check(carried.isEmpty() && session->pendingCount() == 0 && read(stick.standIns[0]) == Before + Line,
              what + ": Carry On saves the second half: " + carried.toStdString());
        const std::string ownNow = read(own);
        const QString error = undo(session).value("error").toString();
        if (!playerWrote) {
            check(error.isEmpty() && read(own) == Before && read(db) == dbBefore && stick.asBefore(),
                  what + ": Undo Last Save takes back the click: " + error.toStdString());
        } else {
            check(error.contains(QStringLiteral("the rekordbox library on USB Stick S5 has changed since that save"))
                      && read(own) == ownNow && ownNow.find("a play written by a player\n") != std::string::npos
                      && (!editAgain || ownNow.find(Again) != std::string::npos),
                  what + ": the first half's file changed while the stick was out: refused: " + error.toStdString());
        }
        std::cout << what << " (Undo after Carry On, halves with other files) done\n";
    }

    // 26. A save this session saw cut off has no fingerprints: Carry On's
    //     stamps of its files stand in, kept through the discard the undo
    //     needs. A file that reads otherwise is refused and named; one
    //     only its time moved on is not; one that cannot be read keeps
    //     the offer.
    if (runs(2, "26")) {
        const auto cutOff = [&](const char *name, const std::function<void(Stick &)> &prepare = {}) {
            auto stick = std::make_unique<Stick>(scratch / name);
            if (prepare) {
                prepare(*stick);
            }
            LibraryEditSession *session = open(QStringLiteral("lib-s5-") + QString::fromLatin1(name), *stick);
            check(pullMidSave(session, *stick), std::string(name) + ": the pull leaves an interrupted save");
            pulled = false;
            session->setStickPresent(true, QStringLiteral("hardware"));
            session->discard();
            check(session->interruptedSave(), std::string(name) + ": discarded, the undo stays on offer");
            return std::make_pair(std::move(stick), session);
        };
        {
            auto [stick, session] = cutOff("twenty");
            write(stick->standIns[0], read(stick->standIns[0]) + "a play written by a player\n");
            const QString error = undo(session).value("undoQuestion").toString();
            check(error == CannotTell + QStringLiteral("this was changed: the rekordbox library.") + PutBack,
                  "case 26: a file the cut-off save wrote changed: asked: " + error.toStdString());
            session->declineUndoQuestion();
            // The offer stays: the stick holds part of the save.
            check(stick->lines() == std::vector<int>{1, 0, 0} && session->canUndo(),
                  "case 26: nothing restored (lines " + said(stick->lines()) + "), the offer stays");
            std::cout << "case 26 (interrupted, a file it wrote changed since: asked, no) done\n";
        }
        {
            auto [stick, session] = cutOff("twenty-b");
            fs::last_write_time(stick->standIns[0], fs::last_write_time(stick->standIns[0]) - std::chrono::hours(1));
            const QString error = undo(session).value("error").toString();
            check(error.isEmpty() && stick->asBefore(), "case 26b: only a time moved: undone " + error.toStdString());
            std::cout << "case 26b (interrupted, only a time moved: undone) done\n";
        }
        {
            auto [stick, session] = cutOff("twenty-c");
            const std::string held = pathToUtf8(stick->standIns[0]);
            infrastructure::fileIsUnreadableForTesting() = [held](const std::string &path) { return path == held; };
            const QString error = undo(session).value("error").toString();
            infrastructure::fileIsUnreadableForTesting() = nullptr;
            check(error.startsWith(QStringLiteral("Undo Last Save did not restore anything: Seabass could not read the "
                                                  "rekordbox library on USB Stick S5")),
                  "case 26c: unreadable: refused: " + error.toStdString());
            check(stick->lines() == std::vector<int>{1, 0, 0} && session->canUndo(),
                  "case 26c: nothing written, the offer stays");
            const QString again = undo(session).value("error").toString();
            check(again.isEmpty() && stick->asBefore(), "case 26c: readable again, undone " + again.toStdString());
            std::cout << "case 26c (interrupted, a file that cannot be read: refused, offer kept) done\n";
        }
        // 26d. A change that keeps the size and the first 100 bytes, to a
        //      file the cut-off save wrote: told by what the save wrote.
        {
            // Longer than the 100 bytes a stamp reads.
            auto [stick, session] = cutOff("twenty-d", [](Stick &s) { write(s.standIns[0], std::string(200, 'p') + "\n" + Before); });
            std::string text = read(stick->standIns[0]);
            check(text.size() > 150 && text.find(Line) != std::string::npos, "case 26d: the cut-off save wrote the long file");
            text[150] = 'q';
            write(stick->standIns[0], text);
            const QString error = undo(session).value("undoQuestion").toString();
            check(error.startsWith(CannotTell + QStringLiteral("this was changed: the rekordbox library")),
                  "case 26d: a same-size change: asked: " + error.toStdString());
            check(read(stick->standIns[0]) == text && session->canUndo(), "case 26d: nothing restored, the offer stays");
            std::cout << "case 26d (interrupted, a same-size change: asked) done\n";
        }
    }

    // ---- 29. Undo Last Save pulled halfway, pressed again (#413) ------------------------------------
    // A file is then as the save left it, or as the undo began to put it
    // back; anything else is newer work.
    if (runs(2, "29")) {
        // The undo of a finished save, pulled as it begins to write `at`
        // (a step of that write: Write or Flush).
        const auto pulledUndo = [&](const char *name, const std::string &at, infrastructure::DurableStep when) {
            auto stick = std::make_unique<Stick>(scratch / name);
            LibraryEditSession *session = open(QStringLiteral("lib-s5-") + QString::fromLatin1(name), *stick);
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            pulled = false;
            session->stage(std::make_unique<LineChange>(stick->files(), false));
            session->save();
            check(finishOne(finished).value("error").toString().isEmpty(), std::string(name) + ": saved");
            infrastructure::setDurableStepFailureForTests([at, when](const std::string &path, infrastructure::DurableStep step) {
                if (!pulled && step == when && path.find(at) != std::string::npos
                    && path.find("/Seabass/") == std::string::npos) {
                    pulled = true;
                }
                return pulled ? EIO : 0;
            });
            const QString first = undo(session).value("error").toString();
            infrastructure::setDurableStepFailureForTests(
                [](const std::string &, infrastructure::DurableStep) { return pulled ? EIO : 0; });
            session->setStickPresent(false, QStringLiteral("hardware"));
            check(!first.isEmpty() && session->interruptedSave(),
                  std::string(name) + ": the undo was cut off: " + first.toStdString());
            pulled = false;
            session->setStickPresent(true, QStringLiteral("hardware"));
            session->discard();
            return std::make_pair(std::move(stick), session);
        };
        // 29. Pulled between two files: pressed again, undone.
        {
            auto [stick, session] = pulledUndo("twenty-three", "stand-in-onelibrary", infrastructure::DurableStep::Write);
            check(stick->lines() != std::vector<int>{1, 1, 1}, "case 29: partly undone ("
                  + said(stick->lines()) + ")");
            const QString error = undo(session).value("error").toString();
            check(error.isEmpty() && stick->asBefore(), "case 29: pressed again, undone " + error.toStdString());
            std::cout << "case 29 (an undo pulled between two files: pressed again, undone) done\n";
        }
        // 29b. A player wrote a file after the pull: refused, offer stays.
        {
            auto [stick, session] = pulledUndo("twenty-three-b", "stand-in-onelibrary", infrastructure::DurableStep::Write);
            write(stick->standIns[2], read(stick->standIns[2]) + "a play written by a player\n");
            const QString error = undo(session).value("undoQuestion").toString();
            check(error.startsWith(CannotTell + QStringLiteral("this was changed: the Engine library.")),
                  "case 29b: asked: " + error.toStdString());
            check(session->canUndo() && read(stick->standIns[2]).find("a play written") != std::string::npos,
                  "case 29b: nothing restored, the offer stays");
            std::cout << "case 29b (a player wrote after the undo was pulled: asked, offer kept) done\n";
        }
        // 29c. The file being written at the pull, damaged: the question;
        //      no writes nothing and keeps the offer, yes undoes.
        {
            auto [stick, session] = pulledUndo("twenty-three-c", "stand-in-onelibrary", infrastructure::DurableStep::Write);
            write(stick->standIns[1], "torn by the pull");
            QSignalSpy asked(session, &LibraryEditSession::saveFinished);
            session->undoLastSave();
            const QVariantMap summary = finishOne(asked);
            const QString question = summary.value("undoQuestion").toString();
            check(question.startsWith(CannotTell + QStringLiteral("this was changed: the rekordbox library.")),
                  "case 29c: the question: " + question.toStdString());
            session->declineUndoQuestion();
            check(read(stick->standIns[1]) == "torn by the pull" && session->canUndo(),
                  "case 29c: no: nothing written, the offer stays");
            // Asked again, and this time yes.
            QSignalSpy again(session, &LibraryEditSession::saveFinished);
            session->undoLastSave();
            check(!finishOne(again).value("undoQuestion").toString().isEmpty(), "case 29c: asked again");
            QSignalSpy yes(session, &LibraryEditSession::saveFinished);
            session->undoLastSaveOverAsked();
            const QString error = finishOne(yes).value("error").toString();
            check(error.isEmpty() && stick->asBefore(), "case 29c: yes: undone " + error.toStdString());
            std::cout << "case 29c (the file in progress damaged: asked, no, then yes) done\n";
        }
        // 29d. An undo that fails with the stick still there: its rollback
        //      puts the save's bytes back with new times. Pressed again,
        //      undone (#413).
        {
            auto stick = std::make_unique<Stick>(scratch / "twenty-three-d");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-twenty-three-d"), *stick);
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            pulled = false;
            session->stage(std::make_unique<LineChange>(stick->files(), false));
            session->save();
            check(finishOne(finished).value("error").toString().isEmpty(), "case 29d: saved");
            std::this_thread::sleep_for(std::chrono::milliseconds(2500));
            bool failedOnce = false;
            infrastructure::setDurableStepFailureForTests([&failedOnce](const std::string &path, infrastructure::DurableStep step) {
                if (!failedOnce && step == infrastructure::DurableStep::Write
                    && path.find("stand-in-onelibrary") != std::string::npos && path.find("/Seabass/") == std::string::npos) {
                    failedOnce = true;
                    return ENOSPC;
                }
                return 0;
            });
            const QString first = undo(session).value("error").toString();
            infrastructure::setDurableStepFailureForTests(
                [](const std::string &, infrastructure::DurableStep) { return pulled ? EIO : 0; });
            check(first.startsWith(QStringLiteral("Undo Last Save stopped: the rekordbox library could not be put back: "
                                                  "the stick is full.")),
                  "case 29d: says what and why, without a path (#418): " + first.toStdString());
            check(failedOnce && !first.isEmpty() && stick->lines() == std::vector<int>{1, 1, 1} && session->canUndo(),
                  "case 29d: the undo failed and went back whole (lines " + said(stick->lines()) + "): "
                      + first.toStdString());
            const QString error = undo(session).value("error").toString();
            check(error.isEmpty() && stick->asBefore(), "case 29d: pressed again, undone " + error.toStdString());
            std::cout << "case 29d (an undo failed with the stick there: pressed again, undone) done\n";
        }
        // 29e. A save that moved a song; its undo pulled just after it
        //      moved the song back. Pressed again, undone: the song at its
        //      old name is as the save left it at the new one.
        {
            auto stick = std::make_unique<Stick>(scratch / "twenty-three-e", Pullable::Yes);
            const fs::path from = stick->root / "Contents" / "old-name.mp3";
            const fs::path to = stick->root / "Contents" / "new-name.mp3";
            fs::create_directories(from.parent_path());
            write(from, std::string(4096, 'm'));
            LibraryEditSession *session = open(QStringLiteral("lib-s5-twenty-three-e"), *stick);
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            pulled = false;
            session->stage(std::make_unique<MoveChange>(from, to, stick->files()));
            session->save();
            check(finishOne(finished).value("error").toString().isEmpty() && fs::exists(to) && !fs::exists(from),
                  "case 29e: saved, the song moved");
            // Pulled at the first write to the stick after the move back: its
            // folder goes, as a pulled stick takes it. Not at the edit lock's
            // renewal beside the stick, which can come before the move.
            static bool armed = false;
            armed = false;
            const fs::path root = stick->root;
            infrastructure::backup::FilesystemBackupStore::setBeforeRestoreMoveForTesting(
                [](const std::string &, std::size_t) { armed = true; });
            infrastructure::setDurableStepFailureForTests([root](const std::string &path, infrastructure::DurableStep step) {
                const std::string stickRoot = pathToUtf8(root);
                if (armed && !pulled && step == infrastructure::DurableStep::Write && path.starts_with(stickRoot)
                    && path.find("/Seabass/", stickRoot.size()) == std::string::npos) {
                    pull(root);
                    pulled = true;
                }
                return pulled ? EIO : 0;
            });
            const QString first = undo(session).value("error").toString();
            infrastructure::backup::FilesystemBackupStore::setBeforeRestoreMoveForTesting({});
            infrastructure::setDurableStepFailureForTests(
                [](const std::string &, infrastructure::DurableStep) { return pulled ? EIO : 0; });
            session->setStickPresent(false, QStringLiteral("hardware"));
            putBack(root);
            pulled = false;
            session->setStickPresent(true, QStringLiteral("hardware"));
            session->discard();
            check(!first.isEmpty() && session->interruptedSave() && session->canUndo() && fs::exists(from)
                      && !fs::exists(to) && stick->lines() == std::vector<int>{1, 1, 1},
                  "case 29e: the undo was cut off after moving the song back (lines " + said(stick->lines())
                      + "): " + first.toStdString());
            const QString error = undo(session).value("error").toString();
            check(error.isEmpty() && stick->asBefore() && fs::exists(from) && !fs::exists(to),
                  "case 29e: pressed again, undone " + error.toStdString());
            std::cout << "case 29e (an undo pulled after it moved a song back: pressed again, undone) done\n";
        }
        // 29f to 29j: the undo of a save that moved a song, pulled before
        // the song is back at its old name (#442).
        // `renameLost`: pulled after the move back, which the stick had not
        // kept: the undo has it noted, the song still has the new name.
        // `whileOut` changes the stick before the session sees it again.
        const auto movedThenPulled = [&](const std::string &name, const fs::path &oldPlace, const fs::path &newPlace,
                                         const std::string &song, bool renameLost,
                                         const std::function<void(const fs::path &, const fs::path &)> &whileOut) {
            auto stick = std::make_unique<Stick>(scratch / name, Pullable::Yes);
            const fs::path root = stick->root;
            const fs::path from = root / oldPlace;
            const fs::path to = root / newPlace;
            fs::create_directories(to.parent_path());
            write(from, song);
            LibraryEditSession *session = open(QStringLiteral("lib-s5-") + QString::fromStdString(name), *stick);
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            pulled = false;
            session->stage(std::make_unique<MoveChange>(from, to, stick->files()));
            session->save();
            check(finishOne(finished).value("error").toString().isEmpty() && fs::exists(to) && !fs::exists(from),
                  name + ": saved, the song moved");
            std::atomic<bool> armed{false};
            infrastructure::backup::FilesystemBackupStore::setBeforeRestoreMoveForTesting(
                [&armed, root, renameLost](const std::string &, std::size_t) {
                    armed = true;
                    if (!renameLost && !pulled) {
                        pull(root);
                        pulled = true;
                    }
                });
            infrastructure::setDurableStepFailureForTests(
                [&armed, root](const std::string &path, infrastructure::DurableStep step) {
                    const std::string stickRoot = pathToUtf8(root);
                    if (armed && !pulled && step == infrastructure::DurableStep::Write && path.starts_with(stickRoot)
                        && path.find("/Seabass/", stickRoot.size()) == std::string::npos) {
                        pull(root);
                        pulled = true;
                    }
                    return pulled ? EIO : 0;
                });
            const QString first = undo(session).value("error").toString();
            infrastructure::backup::FilesystemBackupStore::setBeforeRestoreMoveForTesting({});
            infrastructure::setDurableStepFailureForTests(
                [](const std::string &, infrastructure::DurableStep) { return pulled ? EIO : 0; });
            session->setStickPresent(false, QStringLiteral("hardware"));
            putBack(root);
            pulled = false;
            if (renameLost) {
                check(fs::exists(from) && !fs::exists(to), name + ": the song was moved back before the pull");
                std::error_code ec;
                fs::rename(from, to, ec);
            }
            check(armed && !first.isEmpty() && read(to) == song && !fs::exists(from)
                      && stick->lines() == std::vector<int>{1, 1, 1},
                  name + ": the undo was cut off, the song at its new name (lines " + said(stick->lines()) + "): "
                      + first.toStdString());
            if (whileOut) {
                whileOut(from, to);
            }
            session->setStickPresent(true, QStringLiteral("hardware"));
            session->discard();
            check(session->interruptedSave() && session->canUndo(), name + ": Undo Last Save is still offered");
            return std::make_tuple(std::move(stick), session, from, to);
        };
        const fs::path oldName = fs::path("Contents") / "old-name.mp3";
        const fs::path newName = fs::path("Contents") / "new-name.mp3";
        const std::string song(4096, 'm');
        // One of 2 MB or more is known by its ends and its time.
        const std::string longSong(3 << 20, 'm');
        const QString AsksNewName = CannotTell + QStringLiteral("this was changed: new-name.mp3.") + PutBack;
        const QString AsksOldName = CannotTell + QStringLiteral("this was changed: old-name.mp3.") + PutBack;

        // 29f. Nothing changed: undone, and nothing asked. A yes is given if
        //      it does ask, so what Put back does then is checked too.
        {
            struct Case
            {
                std::string name;
                fs::path from;
                fs::path to;
                std::string song;
                bool renameLost;
            };
            for (const Case &c : {Case{"twenty-three-f", oldName, newName, song, false},
                                  Case{"twenty-three-f-folder", fs::path("Contents") / "Old Artist" / "song.mp3",
                                       fs::path("Contents") / "New Artist" / "song.mp3", longSong, false},
                                  Case{"twenty-three-f-lost", oldName, newName, song, true}}) {
                auto [stick, session, from, to] = movedThenPulled(c.name, c.from, c.to, c.song, c.renameLost, {});
                QString asked;
                const QString error = undoAnsweringYes(session, &asked).value("error").toString();
                check(asked.isEmpty(), "case 29f, " + c.name + ": not asked: " + asked.toStdString());
                check(error.isEmpty() && read(from) == c.song && !fs::exists(to) && stick->asBefore() && !session->canUndo(),
                      "case 29f, " + c.name + ": the song has its old name again, undone: " + error.toStdString());
            }
            std::cout << "case 29f (an undo pulled before it moved a song back: not asked, undone) done\n";
        }
        // 29g. The song was changed at its new name: asked about it alone,
        //      also with its size the same. No leaves it; Put back moves it
        //      to its old name as it is now.
        {
            std::string retagged = song;
            retagged[10] = 'n';
            std::string longRetagged = longSong;
            longRetagged[longSong.size() / 2] = 'n';
            struct Case
            {
                std::string name;
                std::string song;
                std::string changed;
            };
            for (const Case &c : {Case{"twenty-three-g", song, retagged},
                                  Case{"twenty-three-g-longer", song, std::string(5000, 'n')},
                                  Case{"twenty-three-g-middle", longSong, longRetagged}}) {
                auto [stick, session, from, to] =
                    movedThenPulled(c.name, oldName, newName, c.song, false, [&c](const fs::path &, const fs::path &at) {
                        const auto time = fs::last_write_time(at);
                        write(at, c.changed);
                        fs::last_write_time(at, time + std::chrono::seconds(60));
                    });
                const QString question = undo(session).value("undoQuestion").toString();
                check(question == AsksNewName, "case 29g, " + c.name + ": asked about the song: " + question.toStdString());
                session->declineUndoQuestion();
                check(read(to) == c.changed && !fs::exists(from) && stick->lines() == std::vector<int>{1, 1, 1}
                          && session->canUndo(),
                      "case 29g, " + c.name + ": no: nothing written, the offer stays");
                const QString error = undoAnsweringYes(session).value("error").toString();
                check(error.isEmpty() && read(from) == c.changed && !fs::exists(to) && stick->asBefore(),
                      "case 29g, " + c.name + ": yes: moved back as it is now, undone: " + error.toStdString());
            }
            std::cout << "case 29g (the same, the song changed since: asked, yes keeps its new content) done\n";
        }
        // 29h. Another file has the old name, or half a copy of the song:
        //      asked, and never written over, also after a yes.
        for (const bool halfCopy : {false, true}) {
            const std::string name = halfCopy ? "twenty-three-h-half" : "twenty-three-h";
            const std::string other = halfCopy ? song.substr(0, song.size() / 2) : std::string("another song");
            auto [stick, session, from, to] = movedThenPulled(
                name, oldName, newName, song, false, [&other](const fs::path &at, const fs::path &) { write(at, other); });
            QString asked;
            const QString error = undoAnsweringYes(session, &asked).value("error").toString();
            check(asked == AsksOldName, "case 29h, " + name + ": asked about the old name: " + asked.toStdString());
            check(error.contains(QStringLiteral("there is a file in both places")) && read(from) == other && read(to) == song
                      && stick->lines() == std::vector<int>{1, 1, 1} && session->canUndo(),
                  "case 29h, " + name + ": yes: refused, both files as they were: " + error.toStdString());
            fs::remove(from);
            const QVariantMap again = undo(session);
            check(again.value("error").toString().isEmpty() && read(from) == song && !fs::exists(to) && stick->asBefore(),
                  "case 29h, " + name + ": the other file moved away, undone and not asked: "
                      + again.value("error").toString().toStdString());
            std::cout << "case 29h, " << name << " (the old name taken since: asked, never written over) done\n";
        }
        // 29i. The song is at neither name: asked about the new one, and
        //      told where to put the song back.
        {
            auto [stick, session, from, to] = movedThenPulled("twenty-three-i", oldName, newName, song, false,
                                                              [](const fs::path &, const fs::path &at) { fs::remove(at); });
            QString asked;
            const QString error = undoAnsweringYes(session, &asked).value("error").toString();
            check(asked == AsksNewName, "case 29i: asked about the song: " + asked.toStdString());
            check(error.contains(QStringLiteral("the file is in neither place"))
                      && stick->lines() == std::vector<int>{1, 1, 1} && session->canUndo(),
                  "case 29i: yes: refused, nothing written: " + error.toStdString());
            std::cout << "case 29i (the song gone since: asked, then told where to put it back) done\n";
        }
        // 29j. Taken up after a restart: nothing tells what the save left,
        //      and a size alone does not, so it asks. Put back undoes it.
        {
            auto [stick, session, from, to] =
                movedThenPulled("twenty-three-j", oldName, newName, song, false, {});
            registry.closeSession(QStringLiteral("lib-s5-twenty-three-j"));
            LibraryEditSession *later = open(QStringLiteral("lib-s5-twenty-three-j-later"), *stick);
            later->setStickPresent(false, QStringLiteral("hardware"));
            later->setStickPresent(true, QStringLiteral("hardware"));
            check(later->canUndo(), "case 29j: a later session takes the interrupted undo up");
            QString asked;
            const QString error = undoAnsweringYes(later, &asked).value("error").toString();
            check(asked.startsWith(CannotTell + QStringLiteral("these were changed: the rekordbox library"))
                      && asked.contains(QStringLiteral("old-name.mp3")),
                  "case 29j: asked: " + asked.toStdString());
            check(error.isEmpty() && read(from) == song && !fs::exists(to) && stick->asBefore(),
                  "case 29j: yes: the song has its old name again, undone: " + error.toStdString());
            std::cout << "case 29j (the same after a restart: asked, yes undoes) done\n";
        }
    }

    // ---- 30. A database put back beside a -wal a cut-off save left (#413) ----------------------------
    // The -wal is settled into the database before the restored bytes
    // take its name: a pull between the rename and the -wal's removal
    // then leaves nothing SQLite would replay over the restored file.
    if (runs(2, "30")) {
        // A save cut off with its row in the -wal; the offer of its undo,
        // the -wal still beside the database.
        // `before`: a -wal beside it before the save, so the record holds
        // one: an empty one, or one with a row of its own.
        enum class Wal { None, Empty, WithARow };
        const auto cutOffWithWal = [&](const char *name, Wal before = Wal::None) {
            auto stick = std::make_unique<Stick>(scratch / name, Pullable::Yes);
            const fs::path db = stick->engine / "Database2" / "m.db";
            check(runSql(db, "PRAGMA journal_mode=WAL; CREATE TABLE t (x TEXT); INSERT INTO t VALUES ('before')"),
                  std::string(name) + ": a database in WAL mode");
            if (before == Wal::WithARow) {
                check(runSqlLeavingWal(db, "INSERT INTO t VALUES ('earlier')"), std::string(name) + ": a row in its -wal");
            }
            if (before == Wal::Empty) {
                fs::path empty = db;
                empty += "-wal";
                write(empty, "");
            }
            LibraryEditSession *session = open(QStringLiteral("lib-s5-") + QString::fromLatin1(name), *stick);
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            pulled = false;
            session->stage(std::make_unique<WalChange>(stick->root, db, stick->files()));
            session->save();
            const QString cut = finishOne(finished).value("error").toString();
            session->setStickPresent(false, QStringLiteral("hardware"));
            putBack(stick->root);
            fs::path wal = db;
            wal += "-wal";
            check(!cut.isEmpty() && session->interruptedSave() && fs::file_size(wal) > 0
                      && rowsOf(db) == (before == Wal::WithARow ? "before earlier cut " : "before cut "),
                  std::string(name) + ": cut off with the row in the -wal (" + rowsOf(db) + "): " + cut.toStdString());
            pulled = false;
            session->setStickPresent(true, QStringLiteral("hardware"));
            session->discard();
            return std::make_tuple(std::move(stick), session, db, wal);
        };
        // The -wal the cut-off save could not stamp (the stick was gone by
        // its end) is asked about first; yes, and the undo goes on.
        const auto undoSayingYes = [&](LibraryEditSession *session) {
            QSignalSpy asked(session, &LibraryEditSession::saveFinished);
            session->undoLastSave();
            const QVariantMap first = finishOne(asked);
            if (first.value("undoQuestion").toString().isEmpty()) {
                return first.value("error").toString();
            }
            check(first.value("undoQuestion").toString().startsWith(CannotTell + QStringLiteral("this was changed: the Engine library")),
                  "case 30: the unstamped -wal is asked about: " + first.value("undoQuestion").toString().toStdString());
            QSignalSpy yes(session, &LibraryEditSession::saveFinished);
            session->undoLastSaveOverAsked();
            return finishOne(yes).value("error").toString();
        };
        // The stick folder taken away and brought back, as a pull.
        const auto pullNow = [](const fs::path &root) {
            pull(root);
            pulled = true;
        };
        const auto plugBack = [](const fs::path &root) {
            putBack(root);
            pulled = false;
        };
        // 30. Pulled as the -wal is about to go, after the restored bytes
        //     took the database's name: the database reads as restored.
        {
            auto [stick, session, db, wal] = cutOffWithWal("twenty-four");
            const fs::path root = stick->root;
            const std::string walPath = pathToUtf8(wal);
            infrastructure::backup::FilesystemBackupStore::setBeforeRemovalForTesting([root, walPath](const std::string &target) {
                if (!pulled && target == walPath) {
                    pull(root);
                    pulled = true;
                }
            });
            const QString first = undoSayingYes(session);
            infrastructure::backup::FilesystemBackupStore::setBeforeRemovalForTesting({});
            session->setStickPresent(false, QStringLiteral("hardware"));
            plugBack(root);
            session->setStickPresent(true, QStringLiteral("hardware"));
            check(!first.isEmpty() && rowsOf(db) == "before ",
                  "case 30: pulled before the -wal went, the database reads as restored (" + rowsOf(db) + "): "
                      + first.toStdString());
            session->discard();
            const QString error = undo(session).value("error").toString();
            check(error.isEmpty() && rowsOf(db) == "before " && stick->asBefore(),
                  "case 30: pressed again, undone " + error.toStdString());
            std::cout << "case 30 (pulled after the database was put back beside a -wal: reads as restored) done\n";
        }
        // 30b. Pulled between the settling and the restored bytes. The
        //      undo went on over a yes, so the settled database holds what
        //      the -wal held, not proven Seabass's own: pressed again, it
        //      asks again, and yes undoes.
        {
            auto [stick, session, db, wal] = cutOffWithWal("twenty-four-b");
            const fs::path root = stick->root;
            infrastructure::backup::FilesystemBackupStore::setSettleHooksForTesting(
                {}, [root, pullNow](const std::string &) { pullNow(root); }, false);
            const QString first = undoSayingYes(session);
            infrastructure::backup::FilesystemBackupStore::setSettleHooksForTesting({}, {}, false);
            session->setStickPresent(false, QStringLiteral("hardware"));
            plugBack(root);
            session->setStickPresent(true, QStringLiteral("hardware"));
            check(!first.isEmpty() && rowsOf(db) == "before cut " && fs::file_size(wal) == 0,
                  "case 30b: pulled after the settling (" + rowsOf(db) + "): " + first.toStdString());
            session->discard();
            QString again;
            const QString error = undoAnsweringYes(session, &again).value("error").toString();
            check(again.startsWith(CannotTell + QStringLiteral("this was changed: the Engine library.")),
                  "case 30b: pressed again, asked again: " + again.toStdString());
            check(error.isEmpty() && rowsOf(db) == "before " && stick->asBefore(),
                  "case 30b: yes, undone " + error.toStdString());
            std::cout << "case 30b (pulled after settling the -wal: pressed again, undone) done\n";
        }
        // 30c. Pulled while SQLite settles it: the database may be torn,
        //      and the undo asks before it puts it back.
        {
            auto [stick, session, db, wal] = cutOffWithWal("twenty-four-c");
            const fs::path root = stick->root;
            infrastructure::backup::FilesystemBackupStore::setSettleHooksForTesting(
                [root, pullNow](const std::string &) { pullNow(root); }, {}, false);
            const QString first = undoSayingYes(session);
            infrastructure::backup::FilesystemBackupStore::setSettleHooksForTesting({}, {}, false);
            session->setStickPresent(false, QStringLiteral("hardware"));
            plugBack(root);
            session->setStickPresent(true, QStringLiteral("hardware"));
            check(!first.isEmpty(), "case 30c: the undo was cut off: " + first.toStdString());
            {
                std::fstream torn(db, std::ios::in | std::ios::out | std::ios::binary);
                torn.seekp(200);
                torn.write("torn by the pull", 16);
            }
            session->discard();
            QSignalSpy asked(session, &LibraryEditSession::saveFinished);
            session->undoLastSave();
            const QVariantMap answer = finishOne(asked);
            const QString question = answer.value("undoQuestion").toString();
            // The database the settling was writing: one library, however
            // many of its files.
            check(question.startsWith(CannotTell + QStringLiteral("this was changed: the Engine library.")),
                  "case 30c: the question: " + question.toStdString() + " / "
                      + answer.value("error").toString().toStdString() + " (" + rowsOf(db) + ")");
            session->declineUndoQuestion();
            check(session->canUndo(), "case 30c: no: the offer stays");
            std::cout << "case 30c (pulled while settling the -wal: asked) done\n";
        }
        // 30d. SQLite refuses to settle it: the restored database goes in
        //      beside the -wal set aside, and nothing set aside stays.
        {
            auto [stick, session, db, wal] = cutOffWithWal("twenty-four-d");
            infrastructure::backup::FilesystemBackupStore::setSettleHooksForTesting({}, {}, true);
            const QString error = undoSayingYes(session);
            infrastructure::backup::FilesystemBackupStore::setSettleHooksForTesting({}, {}, false);
            fs::path aside = wal;
            aside += ".seabass-aside";
            // Read before the -wal is looked at: SQLite makes an empty one
            // for a database in WAL mode.
            check(error.isEmpty() && (!fs::exists(wal) || fs::file_size(wal) == 0) && rowsOf(db) == "before "
                      && !fs::exists(aside)
                      && stick->asBefore(),
                  "case 30d: put back beside the -wal set aside (" + rowsOf(db) + ", wal " + std::to_string(fs::exists(wal))
                      + ", aside " + std::to_string(fs::exists(aside)) + ", as before " + std::to_string(stick->asBefore())
                      + "): " + error.toStdString());
            std::cout << "case 30d (SQLite refuses to settle: put back beside the -wal set aside) done\n";
        }
        // 30e. The record holds an empty -wal: the stick's, with the cut-off
        //      save's row in it, is settled all the same before the
        //      database is put back.
        {
            auto [stick, session, db, wal] = cutOffWithWal("twenty-four-e", Wal::Empty);
            // The database itself changed too (the row folded in), and a
            // second row left in the -wal: the database is put back, so its
            // -wal is settled first.
            check(runSql(db, "PRAGMA wal_checkpoint(TRUNCATE)") && runSqlLeavingWal(db, "INSERT INTO t VALUES ('more')"),
                  "case 30e: the row folded in, another in the -wal");
            static bool settledIt = false;
            settledIt = false;
            infrastructure::backup::FilesystemBackupStore::setSettleHooksForTesting(
                {}, [](const std::string &) { settledIt = true; }, false);
            const QString error = undoSayingYes(session);
            infrastructure::backup::FilesystemBackupStore::setSettleHooksForTesting({}, {}, false);
            check(settledIt && error.isEmpty() && rowsOf(db) == "before " && stick->asBefore(),
                  "case 30e: settled before the database went back (" + rowsOf(db) + ", settled "
                      + std::to_string(settledIt) + "): " + error.toStdString());
            std::cout << "case 30e (an empty -wal in the record: the stick's settled all the same) done\n";
        }
        // 30f. The record holds a -wal with rows of its own (#418). Pulled
        //      once the database is back and its -wal is not: the stick's
        //      newer -wal must not lie beside it. It reads as the database
        //      alone, an older state, and pressed again it is undone.
        {
            auto [stick, session, db, wal] = cutOffWithWal("twenty-four-f", Wal::WithARow);
            // The row folded in and another in the -wal, so the database is
            // one of the files to put back.
            check(runSql(db, "PRAGMA wal_checkpoint(TRUNCATE)") && runSqlLeavingWal(db, "INSERT INTO t VALUES ('more')"),
                  "case 30f: the rows folded in, another in the -wal");
            const fs::path root = stick->root;
            const fs::path database = db;
            // Asked before anything is written too: only once the database
            // is back, which has not the folded rows.
            infrastructure::fileIsOpenForTesting() = [root, database, pullNow](const std::string &file) {
                if (!pulled && file.ends_with("m.db-wal") && read(database).find("earlier") == std::string::npos) {
                    pullNow(root);
                }
                return false;
            };
            const QString first = undoSayingYes(session);
            infrastructure::fileIsOpenForTesting() = nullptr;
            const bool wasPulled = pulled;
            session->setStickPresent(false, QStringLiteral("hardware"));
            plugBack(root);
            session->setStickPresent(true, QStringLiteral("hardware"));
            const std::string walThen = read(wal);
            check(wasPulled && !first.isEmpty() && rowsOf(db) == "before ",
                  "case 30f: pulled between the database and its -wal, reads as the database alone (" + rowsOf(db)
                      + ", -wal " + std::to_string(walThen.size()) + "): " + first.toStdString());
            session->discard();
            const QString error = undoAnsweringYes(session).value("error").toString();
            check(error.isEmpty() && rowsOf(db) == "before earlier " && stick->asBefore(),
                  "case 30f: pressed again, undone (" + rowsOf(db) + "): " + error.toStdString());
            std::cout << "case 30f (a -wal in the record, pulled before it went back: whole, then undone) done\n";
        }
    }

    // ---- 31. Undo after a cut-off run: proven, or asked (#413) -----------------------------------------
    // Nothing refuses for a file's content after a cut-off run: what is
    // proven Seabass's own passes, everything else goes into one question.
    // Each pull takes the stick's folder away, as a pulled stick does.
    if (runs(2, "31")) {
        const auto pullNow = [](const fs::path &root) {
            pull(root);
            pulled = true;
        };
        const auto plugBack = [](const fs::path &root) {
            putBack(root);
            pulled = false;
        };
        // Pulled as the first durable write to a file named like `at`
        // begins (not a record's own write).
        const auto pullAt = [pullNow](const fs::path &root, const std::string &at) {
            infrastructure::setDurableStepFailureForTests([root, at, pullNow](const std::string &path, infrastructure::DurableStep step) {
                if (!pulled && step == infrastructure::DurableStep::Write && path.find(at) != std::string::npos
                    && path.find("/Seabass/") == std::string::npos) {
                    pullNow(root);
                }
                return pulled ? EIO : 0;
            });
        };
        const auto disarm = [] {
            infrastructure::setDurableStepFailureForTests(
                [](const std::string &, infrastructure::DurableStep) { return pulled ? EIO : 0; });
        };
        // The save staged, pulled at `at`, the stick back, the rest
        // discarded: the undo on offer.
        const auto cutOffAt = [&](LibraryEditSession *session, Stick &stick, std::unique_ptr<PendingChange> change,
                                  const std::string &at, const std::string &what) {
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            pulled = false;
            session->stage(std::move(change));
            pullAt(stick.root, at);
            session->save();
            const QString cut = finishOne(finished).value("error").toString();
            disarm();
            session->setStickPresent(false, QStringLiteral("hardware"));
            plugBack(stick.root);
            session->setStickPresent(true, QStringLiteral("hardware"));
            session->discard();
            check(!cut.isEmpty() && session->interruptedSave() && session->canUndo(),
                  what + ": the save was cut off: " + cut.toStdString());
        };

        // 31a. An import cut off after it copied two songs: the songs are
        //      proven by the hashes the copy took, nothing of them read
        //      whole again; no question, undone. Each record opened once.
        //      A moment after the save the put-back reads a song whole once
        //      more where the disk's times are too coarse to tell another
        //      write (#492); ten seconds after it, on no disk.
        for (const bool aMomentAgo : {true, false}) {
            const std::string what = aMomentAgo ? "case 31a, a moment later" : "case 31a, ten seconds later";
            Stick stick(scratch / (aMomentAgo ? "twenty-five-a" : "twenty-five-a-later"), Pullable::Yes);
            const fs::path sources = scratch / "twenty-five-a-sources";
            fs::remove_all(sources);
            fs::create_directories(sources);
            const std::size_t songBytes = 3 * infrastructure::UndoEndsBytes;
            std::vector<std::pair<fs::path, fs::path>> audio;
            for (int i = 0; i < 2; ++i) {
                const fs::path source = sources / ("song " + std::to_string(i) + ".mp3");
                write(source, std::string(songBytes, static_cast<char>('s' + i)));
                audio.emplace_back(source, stick.root / "Contents" / ("song " + std::to_string(i) + ".mp3"));
            }
            const std::vector<fs::path> analysis{stick.pioneer / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.DAT"};
            LibraryEditSession *session = open(aMomentAgo ? QStringLiteral("lib-s5-twenty-five-a") : QStringLiteral("lib-s5-twenty-five-a-later"), stick);
            cutOffAt(session, stick, std::make_unique<BulkChange>(audio, analysis, std::string(64, 'a'), stick.files()),
                     "stand-in-onelibrary", what);
            check(fs::exists(audio[0].second) && fs::exists(audio[1].second) && stick.lines() == std::vector<int>{1, 0, 0},
                  what + ": the songs copied, one stand-in written (lines " + said(stick.lines()) + ")");
            const auto rounded = std::count_if(audio.begin(), audio.end(), [](const auto &one) { return roundedTime(one.second); });
            const StoppedClock clock(std::max(fs::last_write_time(audio[0].second), fs::last_write_time(audio[1].second))
                                     + std::chrono::seconds(aMomentAgo ? 1 : 10));
            const auto coarse = std::count_if(audio.begin(), audio.end(), [](const auto &one) {
                return infrastructure::timeMayHideAWrite(infrastructure::lastWriteTime(one.second));
            });
            check(aMomentAgo || coarse == 0, what + ": the songs' times tell every write");
            const std::uint64_t readBefore = infrastructure::undoFingerprintBytesRead();
            const std::size_t openedBefore = infrastructure::backup::FilesystemBackupStore::backedUpOpeningsForTesting();
            const QVariantMap undone = undo(session);
            const std::uint64_t read = infrastructure::undoFingerprintBytesRead() - readBefore;
            const std::size_t opened =
                infrastructure::backup::FilesystemBackupStore::backedUpOpeningsForTesting() - openedBefore;
            check(undone.value("undoQuestion").toString().isEmpty() && undone.value("error").toString().isEmpty()
                      && stick.asBefore() && !fs::exists(audio[0].second) && !fs::exists(audio[1].second),
                  what + ": no question, undone: " + undone.value("undoQuestion").toString().toStdString() + " / "
                      + undone.value("error").toString().toStdString());
            // Each song's first and last MB, all of it where its time is one
            // a stick rounded, and the small files whole.
            check(read <= 2 * 2 * infrastructure::UndoEndsBytes + (rounded + coarse) * songBytes + 4096,
                  what + ": no song read whole for nothing (" + std::to_string(read) + " bytes read)");
            check(opened <= session->lastSaveBackups().size() + 1,
                  what + ": each record opened at most once (" + std::to_string(opened) + ")");
            fs::remove_all(sources);
            std::cout << what << " (an import cut off: the copied songs proven, no question) done\n";
        }
        // 31a2. The same, and a player changed the middle of one since:
        //       asked about, and read whole once for all it is compared with.
        {
            Stick stick(scratch / "twenty-five-a2", Pullable::Yes);
            const fs::path source = scratch / "twenty-five-a2-song.mp3";
            const std::size_t songBytes = 3 * infrastructure::UndoEndsBytes;
            write(source, std::string(songBytes, 's'));
            const std::vector<std::pair<fs::path, fs::path>> audio{{source, stick.root / "Contents" / "song.mp3"}};
            const fs::path song = audio[0].second;
            const std::vector<fs::path> analysis{stick.pioneer / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.DAT"};
            LibraryEditSession *session = open(QStringLiteral("lib-s5-twenty-five-a2"), stick);
            cutOffAt(session, stick, std::make_unique<BulkChange>(audio, analysis, std::string(64, 'a'), stick.files()),
                     "stand-in-onelibrary", "case 31a2");
            const auto at = fs::last_write_time(song);
            {
                std::fstream middle(song, std::ios::in | std::ios::out | std::ios::binary);
                middle.seekp(std::streamoff(songBytes / 2));
                middle.write("MOVED CUE", 9);
            }
            fs::last_write_time(song, at + std::chrono::minutes(15));
            const std::uint64_t readBefore = infrastructure::undoFingerprintBytesRead();
            const QString asked = undo(session).value("undoQuestion").toString();
            const std::uint64_t read = infrastructure::undoFingerprintBytesRead() - readBefore;
            check(asked.contains(QStringLiteral("song.mp3")) && fs::exists(song), "case 31a2: asked: " + asked.toStdString());
            check(read <= 2 * infrastructure::UndoEndsBytes + songBytes + 4096,
                  "case 31a2: the song read whole once (" + std::to_string(read) + " bytes read)");
            fs::remove(source);
            std::cout << "case 31a2 (a copied song changed since: asked, read whole once) done\n";
        }
        // 31b. A save cut off after it moved a song Seabass has no
        //      fingerprint of: the song is named in the question; yes
        //      moves it back.
        {
            Stick stick(scratch / "twenty-five-b", Pullable::Yes);
            const fs::path from = stick.root / "Contents" / "old-name.mp3";
            const fs::path to = stick.root / "Contents" / "new-name.mp3";
            fs::create_directories(from.parent_path());
            write(from, std::string(4096, 'm'));
            LibraryEditSession *session = open(QStringLiteral("lib-s5-twenty-five-b"), stick);
            cutOffAt(session, stick, std::make_unique<MoveChange>(from, to, stick.files()), "stand-in-onelibrary",
                     "case 31b");
            check(fs::exists(to) && !fs::exists(from), "case 31b: the song moved");
            QString asked;
            const QVariantMap undone = undoAnsweringYes(session, &asked);
            check(asked == CannotTell + QStringLiteral("this was changed: new-name.mp3.") + PutBack,
                  "case 31b: the moved song asked about: " + asked.toStdString());
            check(undone.value("error").toString().isEmpty() && fs::exists(from) && !fs::exists(to) && stick.asBefore(),
                  "case 31b: yes: moved back, undone " + undone.value("error").toString().toStdString());
            std::cout << "case 31b (a save cut off after a move: the song asked about, yes undoes) done\n";
        }
        // 31b2. The same, and a player wrote into the song since: yes moves
        //       it back as it is now (#418). Without the yes nothing moves,
        //       and nothing goes over a file that has the old name: told
        //       which one to move by hand, and undone after that (#428).
        for (const bool oldPlaceTaken : {false, true}) {
            const std::string name = oldPlaceTaken ? "case 31b2, old place taken" : "case 31b2";
            Stick stick(scratch / (oldPlaceTaken ? "twenty-five-b2-taken" : "twenty-five-b2"), Pullable::Yes);
            const fs::path from = stick.root / "Contents" / "old-name.mp3";
            const fs::path to = stick.root / "Contents" / "new-name.mp3";
            fs::create_directories(from.parent_path());
            write(from, std::string(4096, 'm'));
            LibraryEditSession *session =
                open(oldPlaceTaken ? QStringLiteral("lib-s5-25-b2-taken") : QStringLiteral("lib-s5-25-b2"), stick);
            cutOffAt(session, stick, std::make_unique<MoveChange>(from, to, stick.files()), "stand-in-onelibrary", name);
            const std::string grown(5000, 'n');
            write(to, grown);
            if (oldPlaceTaken) {
                write(from, "another song");
            }
            const std::vector<int> cut = stick.lines();
            const QVariantMap first = undo(session);
            check(first.value("undoQuestion").toString().contains(QStringLiteral("new-name.mp3")) && read(to) == grown
                      && stick.lines() == cut,
                  name + ": asked first, nothing moved: " + first.value("undoQuestion").toString().toStdString());
            const QString error = undoAnsweringYes(session).value("error").toString();
            if (oldPlaceTaken) {
                check(!error.isEmpty() && read(from) == "another song" && read(to) == grown && stick.lines() == cut,
                      name + ": refused, both files as they were: " + error.toStdString());
                check(error.contains(QStringLiteral("that save moved Contents/old-name.mp3 to Contents/new-name.mp3, and now "
                                                    "there is a file in both places. Move the one you don't want off the "
                                                    "stick, then press Undo Last Save again.")),
                      name + ": told what to do: " + error.toStdString());
                fs::remove(from);
                const QString again = undoAnsweringYes(session).value("error").toString();
                check(again.isEmpty() && read(from) == grown && !fs::exists(to) && stick.asBefore(),
                      name + ": one moved away, undone: " + again.toStdString());
            } else {
                check(error.isEmpty() && read(from) == grown && !fs::exists(to) && stick.asBefore(),
                      name + ": moved back with its new content, undone: " + error.toStdString());
            }
            std::cout << name << " (a moved song changed since: yes puts it back as it is) done\n";
        }
        // 31b3. The moved song is gone: told where to put it back (#428).
        {
            Stick stick(scratch / "twenty-five-b3", Pullable::Yes);
            const fs::path from = stick.root / "Contents" / "old-name.mp3";
            const fs::path to = stick.root / "Contents" / "new-name.mp3";
            const std::string song(4096, 'm');
            write(from, song);
            LibraryEditSession *session = open(QStringLiteral("lib-s5-25-b3"), stick);
            cutOffAt(session, stick, std::make_unique<MoveChange>(from, to, stick.files()), "stand-in-onelibrary", "case 31b3");
            fs::remove(to);
            const std::vector<int> cut = stick.lines();
            const QString error = undoAnsweringYes(session).value("error").toString();
            check(error.contains(QStringLiteral("that save moved Contents/old-name.mp3 to Contents/new-name.mp3, and now the "
                                                "file is in neither place. Put it back in one of them, then press Undo Last "
                                                "Save again."))
                      && stick.lines() == cut && session->canUndo(),
                  "case 31b3: told what to do, nothing written: " + error.toStdString());
            write(from, song);
            const QString again = undoAnsweringYes(session).value("error").toString();
            check(again.isEmpty() && read(from) == song && stick.asBefore(), "case 31b3: put back, undone: " + again.toStdString());
            std::cout << "case 31b3 (a moved song gone since: told where to put it back) done\n";
        }
        // 31c. A database in WAL mode the cut-off save backed up; a player
        //      commits to it while the offer stands: in the -wal, and
        //      folded into the file with its first 100 bytes and size
        //      the same. Asked, both times; no puts nothing back.
        for (const bool folded : {false, true}) {
            const std::string what = folded ? "case 31c (folded)" : "case 31c (in the -wal)";
            Stick stick(scratch / (folded ? "twenty-five-c-folded" : "twenty-five-c"), Pullable::Yes);
            const fs::path db = stick.engine / "Database2" / "m.db";
            check(runSql(db, "PRAGMA journal_mode=WAL; CREATE TABLE t (x TEXT); INSERT INTO t VALUES ('before')"),
                  what + ": a database in WAL mode");
            const std::string dbBefore = read(db);
            LibraryEditSession *session = open(QStringLiteral("lib-s5-25c-") + (folded ? QStringLiteral("f") : QStringLiteral("w")), stick);
            // The database is in the save's records; only the stand-ins
            // are written.
            class BacksUpDatabase : public LineChange
            {
            public:
                BacksUpDatabase(std::vector<std::string> files, std::string db) : LineChange(std::move(files), false), m_db(std::move(db)) {}
                std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override
                {
                    std::vector<BackupTarget> targets{{m_db, "carry-on-test"},
                                                      {m_db + "-wal", "carry-on-test", true},
                                                      {m_db + "-journal", "carry-on-test", true}};
                    for (auto &target : LineChange::filesToBackup(ctx)) {
                        targets.push_back(target);
                    }
                    return targets;
                }

            private:
                std::string m_db;
            };
            cutOffAt(session, stick, std::make_unique<BacksUpDatabase>(stick.files(), pathToUtf8(db)),
                     "stand-in-onelibrary", what);
            if (folded) {
                check(runSql(db, "INSERT INTO t VALUES ('player')"), what + ": a player's commit, checkpointed");
                std::string now = read(db);
                check(now.size() == dbBefore.size() && now.compare(0, 100, dbBefore, 0, 100) == 0
                          && now != dbBefore,
                      what + ": the file's size and first 100 bytes as before, the content not");
            } else {
                check(runSqlLeavingWal(db, "INSERT INTO t VALUES ('player')"), what + ": a player's commit in the -wal");
            }
            const QVariantMap first = undo(session);
            const QString asked = first.value("undoQuestion").toString();
            check(asked.startsWith(CannotTell + QStringLiteral("this was changed: the Engine library.")),
                  what + ": asked: " + asked.toStdString() + " / " + first.value("error").toString().toStdString());
            session->declineUndoQuestion();
            check(rowsOf(db) == "before player " && session->canUndo() && stick.lines() == std::vector<int>{1, 0, 0},
                  what + ": no: nothing put back (" + rowsOf(db) + ")");
            std::cout << what << " (a player's commit after a cut-off save: asked) done\n";
        }
        // 31d. A database written in place by a save cut off, then the
        //      undo, after yes, cut off too: pressed again, the stick goes
        //      back to before the save.
        {
            Stick stick(scratch / "twenty-five-d", Pullable::Yes);
            const fs::path db = stick.engine / "Database2" / "m.db";
            check(runSql(db, "PRAGMA journal_mode=DELETE; CREATE TABLE t (x TEXT); INSERT INTO t VALUES ('before')"),
                  "case 31d: a database made");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-twenty-five-d"), stick);
            cutOffAt(session, stick,
                     std::make_unique<HalfChange>(QStringLiteral("test:31d"), false, db, stick.files(), false, false),
                     "stand-in-onelibrary", "case 31d");
            check(rowsOf(db) == "before test:31d ", "case 31d: the row in place (" + rowsOf(db) + ")");
            const QVariantMap first = undo(session);
            check(first.value("undoQuestion").toString().startsWith(CannotTell + QStringLiteral("this was changed: the Engine library")),
                  "case 31d: the database the save wrote through SQLite asked about: "
                      + first.value("undoQuestion").toString().toStdString() + " / "
                      + first.value("error").toString().toStdString());
            // Yes, and the undo is pulled as it writes a stand-in back.
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            pullAt(stick.root, "stand-in");
            session->undoLastSaveOverAsked();
            const QString second = finishOne(finished).value("error").toString();
            disarm();
            session->setStickPresent(false, QStringLiteral("hardware"));
            plugBack(stick.root);
            session->setStickPresent(true, QStringLiteral("hardware"));
            session->discard();
            check(!second.isEmpty() && session->canUndo(), "case 31d: the undo was cut off: " + second.toStdString());
            const QVariantMap third = undoAnsweringYes(session);
            check(third.value("error").toString().isEmpty() && rowsOf(db) == "before " && stick.asBefore(),
                  "case 31d: pressed again, undone (" + rowsOf(db) + ", lines " + said(stick.lines()) + "): "
                      + third.value("error").toString().toStdString());
            std::cout << "case 31d (a database in place, two pulls: asked, then undone) done\n";
        }
        // 31e. The offer taken up after a restart, its undo pulled
        //      halfway: pressed again, asked, and undone.
        {
            Stick stick(scratch / "twenty-five-e", Pullable::Yes);
            LibraryEditSession *first = open(QStringLiteral("lib-s5-25e"), stick);
            check(pullMidSave(first, stick), "case 31e: the pull leaves an interrupted save");
            first->discard();
            registry.closeSession(QStringLiteral("lib-s5-25e"));
            pulled = false;
            LibraryEditSession *later = open(QStringLiteral("lib-s5-25e-later"), stick);
            later->setStickPresent(false, QStringLiteral("hardware"));
            later->setStickPresent(true, QStringLiteral("hardware"));
            check(later->canUndo(), "case 31e: a later session takes the interrupted save up");
            const QVariantMap asked = undo(later);
            check(asked.value("undoQuestion").toString().startsWith(CannotTell + QStringLiteral("this was changed: the rekordbox library")),
                  "case 31e: found after a restart, the file the save wrote asked about: "
                      + asked.value("undoQuestion").toString().toStdString());
            QSignalSpy finished(later, &LibraryEditSession::saveFinished);
            pullAt(stick.root, "stand-in");
            later->undoLastSaveOverAsked();
            const QString cut = finishOne(finished).value("error").toString();
            disarm();
            later->setStickPresent(false, QStringLiteral("hardware"));
            plugBack(stick.root);
            later->setStickPresent(true, QStringLiteral("hardware"));
            later->discard();
            check(!cut.isEmpty() && later->canUndo(), "case 31e: the undo was cut off: " + cut.toStdString());
            const QVariantMap undone = undoAnsweringYes(later);
            check(undone.value("error").toString().isEmpty() && stick.asBefore(),
                  "case 31e: pressed again, undone (lines " + said(stick.lines()) + "): "
                      + undone.value("error").toString().toStdString());
            std::cout << "case 31e (an adopted offer, its undo pulled: asked, undone) done\n";
        }
        // 31f. A file changed again while the question is open: yes counts
        //      for what was asked about, so it asks again.
        {
            Stick stick(scratch / "twenty-five-f", Pullable::Yes);
            LibraryEditSession *session = open(QStringLiteral("lib-s5-twenty-five-f"), stick);
            cutOffAt(session, stick, std::make_unique<LineChange>(stick.files(), false), "stand-in-onelibrary", "case 31f");
            write(stick.standIns[0], read(stick.standIns[0]) + "a play written by a player\n");
            const QVariantMap first = undo(session);
            check(first.value("undoQuestion").toString().startsWith(CannotTell), "case 31f: asked");
            const std::string later = read(stick.standIns[0]) + "another play, while the question is open\n";
            write(stick.standIns[0], later);
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->undoLastSaveOverAsked();
            const QVariantMap again = finishOne(finished);
            check(again.value("undoQuestion").toString().startsWith(CannotTell) && read(stick.standIns[0]) == later
                      && session->canUndo(),
                  "case 31f: changed since the question: asked again, nothing written: "
                      + again.value("undoQuestion").toString().toStdString() + " / "
                      + again.value("error").toString().toStdString());
            QSignalSpy yes(session, &LibraryEditSession::saveFinished);
            session->undoLastSaveOverAsked();
            const QVariantMap undone = finishOne(yes);
            check(undone.value("error").toString().isEmpty() && stick.asBefore(),
                  "case 31f: yes to the new question: undone " + undone.value("error").toString().toStdString());
            std::cout << "case 31f (a file changed while the question is open: asked again) done\n";
        }
        // 31g. Yes, and the undo fails with the stick there: its rollback
        //      puts the player's bytes back, and they are not Seabass's
        //      own for it: pressed again, asked again.
        {
            Stick stick(scratch / "twenty-five-g", Pullable::Yes);
            LibraryEditSession *session = open(QStringLiteral("lib-s5-twenty-five-g"), stick);
            cutOffAt(session, stick, std::make_unique<LineChange>(stick.files(), false), "stand-in-onelibrary", "case 31g");
            const std::string players = read(stick.standIns[0]) + "a play written by a player\n";
            write(stick.standIns[0], players);
            check(undo(session).value("undoQuestion").toString().startsWith(CannotTell), "case 31g: asked");
            // The player's file put back first, then a later write fails.
            bool sawPlayers = false;
            bool failedOnce = false;
            infrastructure::setDurableStepFailureForTests(
                [&sawPlayers, &failedOnce](const std::string &path, infrastructure::DurableStep step) {
                    if (step != infrastructure::DurableStep::Write || path.find("/Seabass/") != std::string::npos
                        || path.find("stand-in") == std::string::npos) {
                        return 0;
                    }
                    if (path.find("stand-in-pdb") != std::string::npos) {
                        sawPlayers = true;
                    } else if (sawPlayers && !failedOnce) {
                        failedOnce = true;
                        return ENOSPC;
                    }
                    return 0;
                });
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->undoLastSaveOverAsked();
            const QString failed = finishOne(finished).value("error").toString();
            disarm();
            check(failedOnce && !failed.isEmpty() && read(stick.standIns[0]) == players && session->canUndo(),
                  "case 31g: the undo failed after the player's file and went back whole: " + failed.toStdString());
            const QVariantMap again = undo(session);
            check(again.value("undoQuestion").toString().startsWith(CannotTell) && read(stick.standIns[0]) == players,
                  "case 31g: pressed again, asked again: " + again.value("undoQuestion").toString().toStdString() + " / "
                      + again.value("error").toString().toStdString());
            session->declineUndoQuestion();
            std::cout << "case 31g (an undo after yes failed: its rollback's bytes not Seabass's own) done\n";
        }
        // 31h. Files are named without their folder, unless two shown read
        //      the same.
        {
            Stick stick(scratch / "twenty-five-h", Pullable::Yes);
            const std::vector<fs::path> files{stick.root / "Contents" / "A" / "notes.txt",
                                              stick.root / "Contents" / "B" / "notes.txt",
                                              stick.root / "Contents" / "C" / "other.txt"};
            std::vector<std::string> names;
            for (const fs::path &file : files) {
                write(file, Before);
                names.push_back(pathToUtf8(file));
            }
            LibraryEditSession *session = open(QStringLiteral("lib-s5-twenty-five-h"), stick);
            cutOffAt(session, stick, std::make_unique<LineChange>(names, false), "other.txt", "case 31h");
            for (const fs::path &file : files) {
                write(file, read(file) + "a play written by a player\n");
            }
            const QString asked = undo(session).value("undoQuestion").toString();
            check(asked.startsWith(CannotTell + QStringLiteral("these were changed: ")) && asked.endsWith(PutBack)
                      && asked.contains(QStringLiteral("Contents/A/notes.txt"))
                      && asked.contains(QStringLiteral("Contents/B/notes.txt"))
                      && asked.contains(QStringLiteral(" other.txt")) && !asked.contains(QStringLiteral("Contents/C")),
                  "case 31h: the names: " + asked.toStdString());
            session->declineUndoQuestion();
            std::cout << "case 31h (names without folders unless two read the same) done\n";
        }
        // 31j. Seabass's own notes among them: said once and last, never by
        //      their file names; what the person knows comes first.
        for (const std::string part : {"notes", "all", "songs", "unreadable"}) {
            const std::string what = "case 31j, " + part;
            Stick stick(scratch / ("twenty-five-j-" + part), Pullable::Yes);
            const fs::path own = stick.root / "Seabass";
            const fs::path contents = stick.root / "Contents";
            std::vector<fs::path> files{own / "f218280f9f29984432d8933494a734c8.tsv.gz",
                                        own / "cue-origins" / "f218280f9f29984432d8933494a734c8.seabass.tsv",
                                        own / "analysis.tsv.gz"};
            QString things;
            if (part == "all") {
                files.insert(files.end(), {contents / "a.mp3", stick.standIns[2], stick.standIns[0]});
                things = QStringLiteral("the rekordbox library, the Engine library, a.mp3 and ");
            } else if (part == "songs") {
                files.insert(files.end(), {contents / "a.mp3", contents / "b.mp3", contents / "c.mp3", contents / "d.mp3",
                                           contents / "e.mp3"});
                things = QStringLiteral("a.mp3, b.mp3, c.mp3, 2 more and ");
            }
            files.push_back(contents / "last.txt");
            std::vector<std::string> names;
            for (const fs::path &file : files) {
                write(file, Before);
                names.push_back(pathToUtf8(file));
            }
            LibraryEditSession *session = open(QStringLiteral("lib-s5-twenty-five-j-") + QString::fromStdString(part), stick);
            cutOffAt(session, stick, std::make_unique<LineChange>(names, false), "last.txt", what);
            files.pop_back();
            for (const fs::path &file : files) {
                write(file, read(file) + "written since\n");
            }
            if (part == "unreadable") {
                infrastructure::fileIsUnreadableForTesting() = [own = pathToUtf8(own)](const std::string &path) {
                    return path.rfind(own, 0) == 0 && path.find("backups") == std::string::npos;
                };
            }
            const QVariantMap answer = undo(session);
            infrastructure::fileIsUnreadableForTesting() = nullptr;
            const QString asked = answer.value("undoQuestion").toString();
            const QString error = answer.value("error").toString();
            if (part == "unreadable") {
                check(asked.isEmpty()
                          && error.startsWith(QStringLiteral("Undo Last Save did not restore anything: Seabass could not read "
                                                             "Seabass's own notes on USB Stick S5. Close any program that "
                                                             "may have them open, then press Undo Last Save again. ")),
                      what + ": the words: " + error.toStdString());
                continue;
            }
            check(asked == CannotTell + QStringLiteral("these were changed: ") + things
                          + QStringLiteral("Seabass's own notes on this stick.") + PutBack,
                  what + ": the words: " + asked.toStdString() + " / " + error.toStdString());
            session->declineUndoQuestion();
        }
        std::cout << "case 31j (Seabass's own notes in the question: once, and last) done\n";
        // 31i. A -journal that cannot be read (a folder in its place) is not
        //      taken as empty: refused as unreadable, the offer kept.
        {
            Stick stick(scratch / "twenty-five-i", Pullable::Yes);
            const fs::path db = stick.engine / "Database2" / "m.db";
            check(runSql(db, "PRAGMA journal_mode=DELETE; CREATE TABLE t (x TEXT); INSERT INTO t VALUES ('before')"),
                  "case 31i: a database made");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-twenty-five-i"), stick);
            cutOffAt(session, stick,
                     std::make_unique<HalfChange>(QStringLiteral("test:31i"), false, db, stick.files(), false, false),
                     "stand-in-onelibrary", "case 31i");
            const std::string dbCut = read(db);
            fs::path journal = db;
            journal += "-journal";
            fs::create_directories(journal / "in the way");
            const QVariantMap undone = undo(session);
            const QString error = undone.value("error").toString();
            check(undone.value("undoQuestion").toString().isEmpty()
                      && error.startsWith(QStringLiteral("Undo Last Save did not restore anything: Seabass could not read "
                                                         "the Engine library"))
                      && session->canUndo() && read(db) == dbCut,
                  "case 31i: refused as unreadable, the offer kept: " + error.toStdString());
            fs::remove_all(journal);
            std::cout << "case 31i (a -journal that cannot be read is not empty) done\n";
        }
        // 35d. A song the save copied, proven by its first and last MB, is
        //      damaged between them: found while it is copied aside, and
        //      asked about before anything is written.
        {
            Stick stick(scratch / "thirty-five-d", Pullable::Yes);
            const fs::path source = scratch / "thirty-five-d-source.mp3";
            const fs::path song = stick.root / "Contents" / "House" / "new.mp3";
            write(source, std::string(3 * infrastructure::UndoEndsBytes, 's'));
            LibraryEditSession *session = open(QStringLiteral("lib-s5-35d"), stick);
            cutOffAt(session, stick,
                     std::make_unique<BulkChange>(std::vector<std::pair<fs::path, fs::path>>{{source, song}},
                                                  std::vector<fs::path>{}, std::string(), stick.files()),
                     "stand-in-onelibrary", "case 35d");
            check(fs::exists(song), "case 35d: the song copied");
            const testing::ReadStops stops(song, 3);
            const QVariantMap first = undo(session);
            check(first.value("undoQuestion").toString()
                      == QStringLiteral("Seabass can't read the file Contents/House/new.mp3 any more. The interrupted "
                                        "save may have damaged it. Seabass can replace it from the backup, or remove it "
                                        "if that save added it, but can't keep a copy of what is there now.")
                             + LosesSince,
                  "case 35d: asked about: " + first.value("undoQuestion").toString().toStdString() + " / "
                      + first.value("error").toString().toStdString());
            check(fs::exists(song) && stick.lines() == std::vector<int>{1, 0, 0}, "case 35d: nothing is written before the yes");
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->undoLastSaveOverAsked();
            const QVariantMap undone = finishOne(finished);
            check(undone.value("error").toString().isEmpty() && !fs::exists(song) && stick.asBefore(),
                  "case 35d: yes: removed, undone: " + undone.value("undoQuestion").toString().toStdString() + " / "
                      + undone.value("error").toString().toStdString());
            fs::remove(source);
            std::cout << "case 35d (damage found while copying: asked too) done\n";
        }
        // 35u. A library that save did not back up does not read as Carry
        //      On is pressed (#640): the put-back would remove the song the
        //      save copied. Refused, in words that say what to do, with
        //      nothing changed; once it is gone again, Carry On goes through.
        {
            Stick stick(scratch / "thirty-five-u", Pullable::Yes);
            const fs::path source = scratch / "thirty-five-u-source.mp3";
            const fs::path song = stick.root / "Contents" / "House" / "new.mp3";
            write(source, std::string(4096, 's'));
            LibraryEditSession *session = open(QStringLiteral("lib-s5-35u"), stick);
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            pulled = false;
            session->stage(std::make_unique<BulkChange>(std::vector<std::pair<fs::path, fs::path>>{{source, song}},
                                                        std::vector<fs::path>{}, std::string(), stick.files()));
            pullAt(stick.root, "stand-in-onelibrary");
            session->save();
            const QString cut = finishOne(finished).value("error").toString();
            disarm();
            session->setStickPresent(false, QStringLiteral("hardware"));
            plugBack(stick.root);
            session->setStickPresent(true, QStringLiteral("hardware"));
            check(!cut.isEmpty() && session->interruptedSave() && fs::exists(song),
                  "case 35u: cut off after the song: " + cut.toStdString());
            const fs::path db = stick.engine / "Database2" / "m.db";
            write(db, std::string(8192, 'x'));
            const QString error = carryOn(session).value("error").toString();
            check(error.startsWith(QStringLiteral("Seabass could not first put back what the save that did not finish had written: "))
                      && error.contains(QStringLiteral("could not read the Engine library"))
                      && error.contains(QStringLiteral("then press Carry On again"))
                      && error.contains(QStringLiteral("Your changes were not saved and are still staged"))
                      && !error.contains(QStringLiteral("plugged in")),
                  "case 35u: the words: " + error.toStdString());
            check(fs::exists(song) && stick.lines() == std::vector<int>{1, 0, 0} && session->pendingCount() == 1
                      && session->interruptedSave(),
                  "case 35u: nothing changed, Carry On still offered");
            fs::remove(db);
            const QString after = carryOn(session).value("error").toString();
            check(after.isEmpty() && fs::exists(song) && stick.lines() == std::vector<int>{1, 1, 1} && session->pendingCount() == 0,
                  "case 35u: carried on once it is gone: " + after.toStdString());
            fs::remove(source);
            std::cout << "case 35u (a library that does not read stops Carry On's put-back) done\n";
        }
        // 35v. The same library, and a save that finished (#640): Undo asks.
        //      Leave as it is writes nothing and keeps the offer. Put back
        //      leaves the song and takes back everything else, and the
        //      summary says so.
        {
            Stick stick(scratch / "thirty-five-v", Pullable::Yes);
            const fs::path source = scratch / "thirty-five-v-source.mp3";
            const fs::path song = stick.root / "Contents" / "House" / "new.mp3";
            write(source, std::string(4096, 's'));
            LibraryEditSession *session = open(QStringLiteral("lib-s5-35v"), stick);
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            pulled = false;
            session->stage(std::make_unique<BulkChange>(std::vector<std::pair<fs::path, fs::path>>{{source, song}},
                                                        std::vector<fs::path>{}, std::string(), stick.files()));
            session->save();
            const QString saved = finishOne(finished).value("error").toString();
            check(saved.isEmpty() && fs::exists(song), "case 35v: saved: " + saved.toStdString());
            write(stick.engine / "Database2" / "m.db", std::string(8192, 'x'));
            for (const char *press : {"first", "second"}) {
                const QVariantMap asked = undo(session);
                const QString question = asked.value("undoQuestion").toString();
                check(question.startsWith(QStringLiteral("Seabass can't read the Engine library")) && !question.contains(QLatin1String("--")),
                      std::string("case 35v: asked, ") + press + ": " + question.toStdString() + " / "
                          + asked.value("error").toString().toStdString());
                if (std::string(press) == "first") {
                    session->declineUndoQuestion();
                }
                check(fs::exists(song) && stick.lines() == std::vector<int>{1, 1, 1} && session->canUndo(),
                      std::string("case 35v: nothing written, still offered, ") + press);
            }
            // Those two presses are in it too: the yes is the next one.
            finished.clear();
            session->undoLastSaveOverAsked();
            const QVariantMap undone = finishOne(finished);
            check(undone.value("error").toString().isEmpty() && fs::exists(song) && stick.asBefore() && !session->canUndo(),
                  "case 35v: yes: the song stays, the rest went back: " + undone.value("error").toString().toStdString());
            check(undone.value("notes").toString().contains(QStringLiteral("One song that save copied stays on the stick")),
                  "case 35v: the summary says so: " + undone.value("notes").toString().toStdString());
            fs::remove(source);
            std::cout << "case 35v (a library that does not read: asked, and the song stays) done\n";
        }
        // 35f. A guard, green without #428 too.
        //      A song the save only moved does not read: refused as ever,
        //      the undo would neither replace nor remove it.
        {
            Stick stick(scratch / "thirty-five-f", Pullable::Yes);
            const fs::path from = stick.root / "Contents" / "old-name.mp3";
            const fs::path to = stick.root / "Contents" / "new-name.mp3";
            write(from, std::string(4096, 'm'));
            LibraryEditSession *session = open(QStringLiteral("lib-s5-35f"), stick);
            cutOffAt(session, stick, std::make_unique<MoveChange>(from, to, stick.files()), "stand-in-onelibrary",
                     "case 35f");
            const testing::ReadStops stops(to, 3);
            const QVariantMap refused = undo(session);
            check(refused.value("undoQuestion").toString().isEmpty()
                      && refused.value("error").toString().contains(
                          QStringLiteral("could not read the file Contents/new-name.mp3"))
                      && fs::exists(to) && session->canUndo(),
                  "case 35f: refused, not asked: " + refused.value("undoQuestion").toString().toStdString() + " / "
                      + refused.value("error").toString().toStdString());
            std::cout << "case 35f (a damaged song that was only moved: refused) done\n";
        }
    }

    // ---- 32. A plain save after a cut-off one, nothing put back (#418) ---------------------------------
    // It would write on whatever the cut-off save or its rollback left, and
    // end the offer to undo. Over a damaged database it is refused. Cut off by
    // writes that fail: the stick's folder stays where it is.
    if (runs(2, "32")) {
        enum class Left { Whole, DamagedBefore, MDbDamaged, OneLibraryDamaged };
        const auto cutOffLeaving = [&](const std::string &name, Stick &stick, Left left, LibraryEditSession *session,
                                       bool backsUpMDb = true) {
            const fs::path db = stick.engine / "Database2" / "m.db";
            check(runSql(db, "PRAGMA journal_mode=DELETE; CREATE TABLE t (x TEXT); CREATE INDEX t_x ON t(x); "
                             "INSERT INTO t VALUES ('before')"),
                  name + ": a database made");
            if (left == Left::DamagedBefore) {
                check(addRowPastItsIndex(db), name + ": m.db damaged before the save");
            }
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            pulled = false;
            if (backsUpMDb) {
                session->stage(std::make_unique<HalfChange>(QStringLiteral("test:32"), false, db, stick.files(), true, false));
            } else {
                session->stage(std::make_unique<LineChange>(stick.files(), true));
            }
            session->save();
            const QString cut = finishOne(finished).value("error").toString();
            session->setStickPresent(false, QStringLiteral("hardware"));
            pulled = false;
            check(!cut.isEmpty() && session->interruptedSave(), name + ": cut off: " + cut.toStdString());
            if (left == Left::MDbDamaged) {
                check(addRowPastItsIndex(db), name + ": m.db damaged");
            } else if (left == Left::OneLibraryDamaged) {
                write(stick.pioneer / "rekordbox" / "exportLibrary.db", std::string(8192, 'x'));
            }
            session->setStickPresent(true, QStringLiteral("hardware"));
            session->discard();
        };
        const auto stageNext = [](LibraryEditSession *session, const Stick &stick) {
            session->stage(std::make_unique<LineChange>(stick.files(), false, "the next save\n", QStringLiteral("test:32-next")));
        };
        const auto refusedFor = [&](const std::string &name, const QVariantMap &summary, const std::string &database,
                                    const Stick &stick, LibraryEditSession *session) {
            const std::string error = summary.value("error").toString().toStdString();
            check(error.find("did not finish, and " + database) != std::string::npos
                      && error.find("press Undo Last Save") != std::string::npos
                      && error.find("in Manage Backups") != std::string::npos,
                  name + ": refused, and says what to do: " + error);
            check(stick.lines("the next save\n") == std::vector<int>{0, 0, 0}, name + ": nothing is written");
            check(session->pendingCount() == 1, name + ": the change stays staged");
        };
        // Damaged, and not in the backup of the cut-off save: Undo would take
        // that save back and mend nothing.
        const auto notInBackup = [&](const std::string &name, const QVariantMap &summary, const QString &damaged,
                                     const QString &cannot, const Stick &stick, LibraryEditSession *session) {
            const QString error = summary.value("error").toString();
            check(error
                      == QStringLiteral("The last save to USB Stick S5 did not finish, and ") + damaged
                          + QStringLiteral(" damaged, so Seabass wrote nothing. Your changes are still staged. Undo Last Save ")
                          + cannot
                          + QStringLiteral(": what is damaged there is not in the backup of that save. If you have a full "
                                           "backup of the stick, put it back: press Restore\u2026 in Manage Backups. If you "
                                           "have none, press Discard and Undo Last Save (if it is not offered, close Seabass "
                                           "and start it again). It discards your changes and takes the last save back. What "
                                           "it can't repair stays damaged, but Seabass can then save changes to the rest of "
                                           "the stick again."),
                  name + ": told what Undo can't repair: " + error.toStdString());
            check(stick.lines("the next save\n") == std::vector<int>{0, 0, 0} && session->pendingCount() == 1,
                  name + ": nothing is written, the change stays staged");
        };
        // 32. The same session, the cut-off save's changes discarded: Save,
        //     a background save and Save All. Then Undo puts it right.
        {
            Stick stick(scratch / "thirty-two");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-32"), stick);
            cutOffLeaving("case 32", stick, Left::MDbDamaged, session);
            const fs::path db = stick.engine / "Database2" / "m.db";
            const std::string damaged = read(db);
            stageNext(session, stick);
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->save();
            refusedFor("case 32, Save", finishOne(finished), "the Engine library is damaged", stick, session);
            session->saveInBackground();
            refusedFor("case 32, a background save", finishOne(finished), "the Engine library is damaged", stick, session);
            registry.saveAll(false);
            refusedFor("case 32, Save All", finishOne(finished), "the Engine library is damaged", stick, session);
            check(read(db) == damaged, "case 32: the database is not touched");
            session->discard();
            check(session->canUndo(), "case 32: Undo Last Save is still offered");
            const QString error = undoAnsweringYes(session).value("error").toString();
            check(error.isEmpty() && rowsOf(db) == "before " && stick.asBefore(),
                  "case 32: and puts it back whole (" + rowsOf(db) + "): " + error.toStdString());
            stageNext(session, stick);
            QSignalSpy after(session, &LibraryEditSession::saveFinished);
            session->save();
            const QString saved = finishOne(after).value("error").toString();
            check(saved.isEmpty() && stick.lines("the next save\n") == std::vector<int>{1, 1, 1},
                  "case 32: after which the save goes through: " + saved.toStdString());
            std::cout << "case 32 (discarded, then saved over a damaged database: refused, undone, saved) done\n";
        }
        // 32b. Found after a restart, the stick out and back in between.
        {
            Stick stick(scratch / "thirty-two-b");
            LibraryEditSession *first = open(QStringLiteral("lib-s5-32b"), stick);
            cutOffLeaving("case 32b", stick, Left::MDbDamaged, first);
            registry.closeSession(QStringLiteral("lib-s5-32b"));
            LibraryEditSession *later = open(QStringLiteral("lib-s5-32b-later"), stick);
            later->setStickPresent(false, QStringLiteral("hardware"));
            later->setStickPresent(true, QStringLiteral("hardware"));
            stageNext(later, stick);
            QSignalSpy finished(later, &LibraryEditSession::saveFinished);
            later->save();
            refusedFor("case 32b", finishOne(finished), "the Engine library is damaged", stick, later);
            later->discard();
            const QString error = undoAnsweringYes(later).value("error").toString();
            check(error.isEmpty() && rowsOf(stick.engine / "Database2" / "m.db") == "before " && stick.asBefore(),
                  "case 32b: undone: " + error.toStdString());
            std::cout << "case 32b (the same after a restart) done\n";
        }
        // 32c. The databases are whole: saved, as before.
        {
            Stick stick(scratch / "thirty-two-c");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-32c"), stick);
            cutOffLeaving("case 32c", stick, Left::Whole, session);
            stageNext(session, stick);
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->save();
            const QString error = finishOne(finished).value("error").toString();
            check(error.isEmpty() && stick.lines("the next save\n") == std::vector<int>{1, 1, 1},
                  "case 32c: a whole library is saved: " + error.toStdString());
            std::cout << "case 32c (whole databases: saved) done\n";
        }
        // 32e. Damaged before the cut-off save already: refused only until
        //      Undo has taken that save back, which it does.
        {
            Stick stick(scratch / "thirty-two-e");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-32e"), stick);
            cutOffLeaving("case 32e", stick, Left::DamagedBefore, session);
            stageNext(session, stick);
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->save();
            refusedFor("case 32e", finishOne(finished), "the Engine library is damaged", stick, session);
            session->discard();
            const QString undone = undoAnsweringYes(session).value("error").toString();
            check(undone.isEmpty() && stick.asBefore(), "case 32e: undone: " + undone.toStdString());
            stageNext(session, stick);
            QSignalSpy after(session, &LibraryEditSession::saveFinished);
            session->save();
            const QString saved = finishOne(after).value("error").toString();
            check(saved.isEmpty() && stick.lines("the next save\n") == std::vector<int>{1, 1, 1},
                  "case 32e: saved over the damage of before, as ever: " + saved.toStdString());
            std::cout << "case 32e (damaged before the cut-off save: undone, then saved) done\n";
        }
        // 32f. The cut-off save's records are gone, so no Undo could mend
        //      it: a refusal would be for good.
        {
            Stick stick(scratch / "thirty-two-f");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-32f"), stick);
            cutOffLeaving("case 32f", stick, Left::MDbDamaged, session);
            std::vector<fs::path> records;
            for (const auto &entry : fs::directory_iterator(stick.root / "Seabass" / "backups")) {
                if (entry.is_directory()) {
                    records.push_back(entry.path());
                }
            }
            check(!records.empty(), "case 32f: there were records");
            for (const fs::path &record : records) {
                fs::remove_all(record);
            }
            stageNext(session, stick);
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->save();
            const QString saved = finishOne(finished).value("error").toString();
            check(saved.isEmpty() && stick.lines("the next save\n") == std::vector<int>{1, 1, 1},
                  "case 32f: saved: " + saved.toStdString());
            std::cout << "case 32f (nothing left to undo from: saved) done\n";
        }
        // 32g. m.db is whole, but another program holds it, or it cannot be
        //      looked at: that is said, not damage, and the undo comes last,
        //      for when it never can be (#418). The save goes through once it
        //      can be checked.
        for (const bool locked : {true, false}) {
            const std::string name = locked ? "case 32g, locked" : "case 32g, cannot be looked at";
            Stick stick(scratch / (locked ? "thirty-two-g" : "thirty-two-g-link"));
            LibraryEditSession *session = open(locked ? QStringLiteral("lib-s5-32g") : QStringLiteral("lib-s5-32g-link"), stick);
            cutOffLeaving(name, stick, Left::Whole, session);
            const fs::path db = stick.engine / "Database2" / "m.db";
            const std::string whole = read(db);
            stageNext(session, stick);
            sqlite3 *other = nullptr;
            if (locked) {
                check(sqlite3_open(pathToUtf8(db).c_str(), &other) == SQLITE_OK
                          && sqlite3_exec(other, "BEGIN EXCLUSIVE", nullptr, nullptr, nullptr) == SQLITE_OK,
                      name + ": another program holds it");
            } else if (!testing::makeUnlookable(db)) {
                write(db, whole);
                session->discard();
                continue;
            }
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->save();
            const std::string error = finishOne(finished).value("error").toString().toStdString();
            sqlite3_close(other);
            check(error.find(locked ? "did not finish, and m.db could not be checked ("
                                    : "did not finish, and m.db could not be looked at (") != std::string::npos
                      && error.find("then press Save again") != std::string::npos
                      && error.find("your changes are still staged") != std::string::npos,
                  name + ": said, with what to do: " + error);
            const std::size_t undoAdvised = error.find("If it keeps saying this, press Discard and Undo Last Save");
            check(error.find("damaged") == std::string::npos && undoAdvised != std::string::npos
                      && undoAdvised > error.find("then press Save again"),
                  name + ": not called damaged, and the undo comes last: " + error);
            check(session->interruptedSave() && session->canUndo(), name + ": the button it names is there");
            check(stick.lines("the next save\n") == std::vector<int>{0, 0, 0} && session->pendingCount() == 1,
                  name + ": nothing is written, the change stays staged");
            if (locked) {
                check(read(db) == whole, name + ": the database is not touched");
            } else {
                fs::remove(db);
                write(db, whole);
            }
            QSignalSpy after(session, &LibraryEditSession::saveFinished);
            session->save();
            const QString saved = finishOne(after).value("error").toString();
            check(saved.isEmpty() && stick.lines("the next save\n") == std::vector<int>{1, 1, 1},
                  name + ": pressed again, saved: " + saved.toStdString());
            std::cout << name << " (said as not checked, then saved) done\n";
        }
        // 32g2. It keeps saying so: the button that text names, which discards
        //       and undoes, ends it, with m.db still locked. The next save is
        //       not asked to check it (#418). Windows does not replace a file
        //       that is open.
#if !defined(_WIN32)
        {
            Stick stick(scratch / "thirty-two-g2");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-32g2"), stick);
            cutOffLeaving("case 32g2", stick, Left::Whole, session);
            stageNext(session, stick);
            sqlite3 *other = nullptr;
            check(sqlite3_open(pathToUtf8(stick.engine / "Database2" / "m.db").c_str(), &other) == SQLITE_OK
                      && sqlite3_exec(other, "BEGIN EXCLUSIVE", nullptr, nullptr, nullptr) == SQLITE_OK,
                  "case 32g2: another program holds it");
            for (int i = 0; i < 2; ++i) {
                QSignalSpy finished(session, &LibraryEditSession::saveFinished);
                session->save();
                const std::string error = finishOne(finished).value("error").toString().toStdString();
                check(error.find("m.db could not be checked (") != std::string::npos, "case 32g2: said again: " + error);
            }
            session->discard();
            const QString undone = undoAnsweringYes(session).value("error").toString();
            check(undone.isEmpty() && stick.asBefore() && !session->interruptedSave(),
                  "case 32g2: undone: " + undone.toStdString());
            stageNext(session, stick);
            QSignalSpy after(session, &LibraryEditSession::saveFinished);
            session->save();
            const QString saved = finishOne(after).value("error").toString();
            sqlite3_close(other);
            check(saved.isEmpty() && stick.lines("the next save\n") == std::vector<int>{1, 1, 1},
                  "case 32g2: saved after it: " + saved.toStdString());
            std::cout << "case 32g2 (never checked: Discard and Undo Last Save is the way out) done\n";
        }
#endif
        // 32h. m.db cannot be checked because it does not read, the rest of
        //      the stick does: damaged, and Undo is advised, not "press Save
        //      again" for ever (#428). When the backup does not read either,
        //      it is the stick. SQLite is kept out by a folder where the
        //      log would be: no copy to check can be made. Not by a lock:
        //      on Windows a file somebody has open is never called damaged.
        //      The reads that fail are the hook's.
        for (const bool stickFails : {false, true}) {
            const std::string name = stickFails ? "case 32h, the stick" : "case 32h, the file";
            Stick stick(scratch / (stickFails ? "thirty-two-h-stick" : "thirty-two-h"));
            LibraryEditSession *session = open(stickFails ? QStringLiteral("lib-s5-32h-stick") : QStringLiteral("lib-s5-32h"), stick);
            cutOffLeaving(name, stick, Left::Whole, session);
            const fs::path db = stick.engine / "Database2" / "m.db";
            stageNext(session, stick);
            const fs::path inTheWay = stick.engine / "Database2" / "m.db-wal";
            check(fs::create_directory(inTheWay), name + ": SQLite cannot check it");
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            QVariantMap summary;
            {
                const testing::ReadStops stops([db, stickFails](const fs::path &asked) -> std::optional<std::size_t> {
                    std::error_code ec;
                    return fs::equivalent(asked, db, ec) || (stickFails && asked.filename() == "backup.zip")
                               ? std::optional<std::size_t>(3)
                               : std::nullopt;
                });
                session->save();
                summary = finishOne(finished);
            }
            fs::remove(inTheWay);
            if (!stickFails) {
                refusedFor(name, summary, "the Engine library is damaged", stick, session);
            } else {
                const QString error = summary.value("error").toString();
                check(error
                          == QStringLiteral("The last save to USB Stick S5 did not finish. Seabass can't read the Engine "
                                            "library on it, and another file there doesn't read either, so the stick itself "
                                            "may be failing or not plugged in properly. Seabass wrote nothing, and your "
                                            "changes are still staged. Take the stick out and plug it in again, then press "
                                            "Save again. If this comes back, check the stick for errors."),
                      name + ": told to check the stick: " + error.toStdString());
                check(stick.lines("the next save\n") == std::vector<int>{0, 0, 0} && session->pendingCount() == 1,
                      name + ": nothing is written, the change stays staged");
            }
            session->discard();
            std::cout << name << " (does not read) done\n";
        }
#if defined(_WIN32)
        // 32h2. The same reads fail, but another program holds m.db: said as
        //       locked, with what to do, never as damaged. Windows only,
        //       where it can be told that a file is open.
        {
            Stick stick(scratch / "thirty-two-h2");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-32h2"), stick);
            cutOffLeaving("case 32h2", stick, Left::Whole, session);
            const fs::path db = stick.engine / "Database2" / "m.db";
            const std::string whole = read(db);
            stageNext(session, stick);
            sqlite3 *other = nullptr;
            check(sqlite3_open(pathToUtf8(db).c_str(), &other) == SQLITE_OK
                      && sqlite3_exec(other, "BEGIN EXCLUSIVE", nullptr, nullptr, nullptr) == SQLITE_OK,
                  "case 32h2: another program holds it");
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            std::string error;
            {
                const testing::ReadStops stops(db, 3);
                session->save();
                error = finishOne(finished).value("error").toString().toStdString();
            }
            sqlite3_close(other);
            check(error.find("m.db could not be checked (database is locked)") != std::string::npos
                      && error.find("Close any other program that uses the stick") != std::string::npos
                      && error.find("then press Save again") != std::string::npos
                      && error.find("damaged") == std::string::npos,
                  "case 32h2: said as locked, with what to do: " + error);
            check(read(db) == whole && stick.lines("the next save\n") == std::vector<int>{0, 0, 0}
                      && session->pendingCount() == 1 && session->interruptedSave(),
                  "case 32h2: nothing is written, the change stays staged");
            session->discard();
            std::cout << "case 32h2 (does not read while another program holds it: locked) done\n";
        }
#endif
        // 32j. m.db is damaged and the cut-off save never touched it: found
        //      by SQLite, and as a file that does not read (kept from SQLite
        //      by a folder, as in 32h). Undo and the save after it do go
        //      through, as the text says.
        for (const bool unreadable : {false, true}) {
            const std::string name = unreadable ? "case 32j, does not read" : "case 32j, damaged";
            Stick stick(scratch / (unreadable ? "thirty-two-j-read" : "thirty-two-j"));
            LibraryEditSession *session = open(unreadable ? QStringLiteral("lib-s5-32j-read") : QStringLiteral("lib-s5-32j"), stick);
            cutOffLeaving(name, stick, unreadable ? Left::Whole : Left::MDbDamaged, session, false);
            const fs::path db = stick.engine / "Database2" / "m.db";
            stageNext(session, stick);
            const fs::path inTheWay = stick.engine / "Database2" / "m.db-wal";
            std::optional<testing::ReadStops> stops;
            if (unreadable) {
                check(fs::create_directory(inTheWay), name + ": SQLite cannot check it");
                stops.emplace(db, 3);
            }
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->save();
            const QVariantMap summary = finishOne(finished);
            if (unreadable) {
                fs::remove(inTheWay);
            }
            notInBackup(name, summary, QStringLiteral("the Engine library is"), QStringLiteral("can't repair it"), stick, session);
            const std::string before = read(db);
            session->discard();
            const QString undone = undoAnsweringYes(session).value("error").toString();
            check(undone.isEmpty() && stick.asBefore() && read(db) == before,
                  name + ": the save is taken back, m.db is left alone: " + undone.toStdString());
            stops.reset();
            stageNext(session, stick);
            QSignalSpy after(session, &LibraryEditSession::saveFinished);
            session->save();
            const QString saved = finishOne(after).value("error").toString();
            check(saved.isEmpty() && stick.lines("the next save\n") == std::vector<int>{1, 1, 1},
                  name + ": and the next save goes through: " + saved.toStdString());
            std::cout << name << " (not in the backup: no promise that Undo mends it) done\n";
        }
        // 32k. Both are damaged, and the save backed up only one of them.
        {
            Stick stick(scratch / "thirty-two-k");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-32k"), stick);
            cutOffLeaving("case 32k", stick, Left::MDbDamaged, session);
            write(stick.pioneer / "rekordbox" / "exportLibrary.db", std::string(8192, 'x'));
            stageNext(session, stick);
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->save();
            notInBackup("case 32k", finishOne(finished), QStringLiteral("the rekordbox and Engine libraries are"),
                        QStringLiteral("can put the Engine library back, but can't repair the rekordbox library"), stick, session);
            session->discard();
            std::cout << "case 32k (one in the backup, one not) done\n";
        }
        // 32d. The other database, not in the backup of that save.
        {
            Stick stick(scratch / "thirty-two-d");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-32d"), stick);
            cutOffLeaving("case 32d", stick, Left::OneLibraryDamaged, session);
            stageNext(session, stick);
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->save();
            notInBackup("case 32d", finishOne(finished), QStringLiteral("the rekordbox library is"),
                        QStringLiteral("can't repair it"), stick, session);
            session->discard();
            std::cout << "case 32d (exportLibrary.db damaged: refused) done\n";
        }
        // 32i. And export.pdb (#428), not in the backup of that save either.
        {
            Stick stick(scratch / "thirty-two-i");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-32i"), stick);
            cutOffLeaving("case 32i", stick, Left::Whole, session);
            write(stick.pioneer / "rekordbox" / "export.pdb", std::string(8192, 'x'));
            stageNext(session, stick);
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->save();
            notInBackup("case 32i", finishOne(finished), QStringLiteral("the rekordbox library is"),
                        QStringLiteral("can't repair it"), stick, session);
            session->discard();
            std::cout << "case 32i (export.pdb damaged: refused) done\n";
        }
    }

    // ---- 33. A failed save settles an earlier save's log on its way back (#418) ------------------------
    // The earlier save's Undo still knows the files for its own: nothing is
    // refused, and nothing asked. Nothing is pulled.
    if (runs(2, "33")) {
        Stick stick(scratch / "thirty-three");
        const fs::path db = stick.engine / "Database2" / "m.db";
        check(runSql(db, "PRAGMA journal_mode=WAL; CREATE TABLE t (x TEXT); INSERT INTO t VALUES ('before')"),
              "case 33: a database in WAL mode");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-33"), stick);
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulled = false;
        session->stage(std::make_unique<LogRowChange>(db, "first", false));
        session->save();
        const QString first = finishOne(finished).value("error").toString();
        check(first.isEmpty() && rowsOf(db) == "before first " && fs::file_size(pathToUtf8(db) + "-wal") > 0,
              "case 33: saved, its row in the -wal: " + first.toStdString());
        static int settled = 0;
        settled = 0;
        infrastructure::backup::FilesystemBackupStore::setSettleHooksForTesting({}, [](const std::string &) { ++settled; }, false);
        session->stage(std::make_unique<LogRowChange>(db, "second", true));
        session->save();
        const QString second = finishOne(finished).value("error").toString();
        infrastructure::backup::FilesystemBackupStore::setSettleHooksForTesting({}, {}, false);
        check(!second.isEmpty() && settled > 0 && rowsOf(db) == "before first ",
              "case 33: the second save went back, its log settled first (" + rowsOf(db) + ", settled "
                  + std::to_string(settled) + "): " + second.toStdString());
        session->discard();
        check(session->canUndo() && !session->interruptedSave(), "case 33: the first save's Undo is still offered");
        const QVariantMap undone = undo(session);
        check(undone.value("undoQuestion").toString().isEmpty() && undone.value("error").toString().isEmpty()
                  && rowsOf(db) == "before ",
              "case 33: undone without a question (" + rowsOf(db) + "): " + undone.value("undoQuestion").toString().toStdString()
                  + " / " + undone.value("error").toString().toStdString());
        std::cout << "case 33 (a failed save settled the log: the earlier save's Undo still knows it) done\n";
    }

    // ---- 34. the stick is gone when the save takes its lock (#418) --------------------------------------
    if (runs(2, "34")) {
        Stick stick(scratch / "thirty-four", Pullable::Yes);
        LibraryEditSession *session = open(QStringLiteral("lib-s5-34"), stick);
        pulled = false;
        check(session->stage(std::make_unique<LineChange>(stick.files(), false)), "case 34: staged");
        // The session has not heard of it yet.
        pull(stick.root);
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        const std::string error = finishOne(finished).value("error").toString().toStdString();
        check(error == "USB Stick S5 was removed; nothing was changed. Plug the same stick back in and try again.",
              "case 34: said as elsewhere, and no lock file: " + error);
        check(!fs::exists(stick.root), "case 34: nothing is made where it was");
        putBack(stick.root);
        check(stick.asBefore() && session->pendingCount() == 1, "case 34: nothing is written, the change stays staged");
        std::cout << "case 34 (the stick is gone at the lock) done\n";
    }

    // ---- 35. Undo after a cut-off save, over a file that does not read (#428) --------------------------
    // Cut off by writes that fail: the stick's folder stays where it is.
    if (runs(2, "35")) {
        // The save staged, its writes failing from the first to a file named
        // like `at` on (not a record's own), the stick back, the rest
        // discarded: the undo on offer.
        const auto cutOff = [&](LibraryEditSession *session, std::unique_ptr<PendingChange> change, const std::string &at,
                                const std::string &what) {
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            pulled = false;
            session->stage(std::move(change));
            infrastructure::setDurableStepFailureForTests([at](const std::string &path, infrastructure::DurableStep) {
                if (path.find(at) != std::string::npos && path.find("/Seabass/") == std::string::npos) {
                    pulled = true;
                }
                return pulled ? EIO : 0;
            });
            session->save();
            const QString cut = finishOne(finished).value("error").toString();
            infrastructure::setDurableStepFailureForTests(
                [](const std::string &, infrastructure::DurableStep) { return pulled ? EIO : 0; });
            session->setStickPresent(false, QStringLiteral("hardware"));
            pulled = false;
            session->setStickPresent(true, QStringLiteral("hardware"));
            session->discard();
            check(!cut.isEmpty() && session->interruptedSave() && session->canUndo(),
                  what + ": the save was cut off: " + cut.toStdString());
        };
        const auto withDatabase = [&](LibraryEditSession *session, const Stick &stick, const std::string &what) {
            const fs::path db = stick.engine / "Database2" / "m.db";
            check(runSql(db, "PRAGMA journal_mode=DELETE; CREATE TABLE t (x TEXT); INSERT INTO t VALUES ('before')"),
                  what + ": a database made");
            write(stick.pioneer / "rekordbox" / "export.pdb", std::string(8192, 'p'));
            cutOff(session, std::make_unique<HalfChange>(QStringLiteral("test:35"), false, db, stick.files(), false, false),
                   "stand-in-onelibrary", what);
            return db;
        };
        // `file` reads as on a bad sector while it holds what it holds now;
        // `also`, if given, does not read at all.
        const auto damage = [](const fs::path &file, const fs::path &also = {}) {
            return [file, also, damaged = read(file)](const fs::path &asked) -> std::optional<std::size_t> {
                std::error_code ec;
                const bool bad = fs::equivalent(asked, file, ec) && read(file) == damaged;
                return bad || (!also.empty() && fs::equivalent(asked, also, ec)) ? std::optional<std::size_t>(3) : std::nullopt;
            };
        };
        const auto notedRecords = [](const Stick &stick) {
            return infrastructure::backup::interruptedSaveRecords(pathToUtf8(stick.root / "Seabass" / "backups"));
        };
        const QString EngineDamaged = QStringLiteral(
            "Seabass can't read the Engine library any more. The interrupted save may have damaged it. Seabass can "
            "replace it from the backup, but can't keep a copy of what is there now.");
        const QString StickFails = QStringLiteral(
            "Seabass can't read the Engine library on USB Stick S5, and another file there doesn't read either, so the "
            "stick itself may be failing or not plugged in properly. Nothing was changed. Take the stick out and plug "
            "it in again, then press Undo Last Save again. If this comes back, check the stick for errors.");

        // 35a. m.db does not read, the rest of the stick does: asked about,
        //      and nothing is written before the yes.
        {
            Stick stick(scratch / "thirty-five-a");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-35a"), stick);
            const fs::path db = withDatabase(session, stick, "case 35a");
            const std::string cut = read(db);
            const testing::ReadStops stops(damage(db));
            const QVariantMap first = undo(session);
            check(first.value("undoQuestion").toString() == EngineDamaged + LosesSince,
                  "case 35a: the damaged database asked about: " + first.value("undoQuestion").toString().toStdString()
                      + " / " + first.value("error").toString().toStdString());
            check(read(db) == cut && stick.lines() == std::vector<int>{1, 0, 0} && session->canUndo(),
                  "case 35a: nothing is written before the yes");
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->undoLastSaveOverAsked();
            const QVariantMap undone = finishOne(finished);
            check(undone.value("error").toString().isEmpty() && rowsOf(db) == "before " && stick.asBefore(),
                  "case 35a: yes: undone (" + rowsOf(db) + "): " + undone.value("error").toString().toStdString());
            check(undone.value("notes").toString().contains(QStringLiteral("One file was damaged on the stick (m.db)")),
                  "case 35a: and says so: " + undone.value("notes").toString().toStdString());
            std::cout << "case 35a (a damaged database: asked, then replaced) done\n";
        }
        // 35r. The same after a save that finished (#519): closing programs
        //      does not make a damaged database read again, so it is asked
        //      about there too. A no writes nothing and leaves the undo on
        //      offer; an edit staged again after the save is spoken for in
        //      the question. A file that changed since still refuses, and so
        //      does a stick that does not read elsewhere.
        for (const std::string part : {"asked", "changed too", "the stick"}) {
            const std::string what = "case 35r, " + part;
            Stick stick(scratch / ("thirty-five-r-" + part.substr(0, 5)));
            LibraryEditSession *session = open(QStringLiteral("lib-s5-35r-") + QString::fromStdString(part), stick);
            const fs::path db = stick.engine / "Database2" / "m.db";
            check(runSql(db, "PRAGMA journal_mode=DELETE; CREATE TABLE t (x TEXT); INSERT INTO t VALUES ('before')"),
                  what + ": a database made");
            const fs::path pdb = stick.pioneer / "rekordbox" / "export.pdb";
            write(pdb, std::string(8192, 'p'));
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            pulled = false;
            session->stage(std::make_unique<HalfChange>(QStringLiteral("test:35r"), false, db, stick.files(), false, false));
            session->save();
            check(finishOne(finished).value("error").toString().isEmpty() && !session->interruptedSave() && session->canUndo(),
                  what + ": saved");
            const std::string saved = read(db);
            const testing::ReadStops stops(damage(db, part == "the stick" ? pdb : fs::path()));
            if (part == "changed too") {
                write(stick.standIns[1], read(stick.standIns[1]) + "changed since\n");
            }
            if (part == "asked") {
                check(session->stageAgain(std::make_unique<LineChange>(stick.files(), false, "again\n", QStringLiteral("test:35r-again"))),
                      what + ": an edit staged again");
            }
            const QVariantMap first = undo(session);
            const QString question = first.value("undoQuestion").toString();
            const QString error = first.value("error").toString();
            check(read(db) == saved && stick.lines() == std::vector<int>{1, 1, 1}, what + ": nothing is written before a yes");
            if (part != "asked") {
                check(question.isEmpty()
                          && (part == "the stick" ? error.contains(StickFails) && session->canUndo()
                                                  : error.contains(QStringLiteral("the rekordbox library on USB Stick S5 has "
                                                                                  "changed since that save"))),
                      what + ": refused: " + question.toStdString() + " / " + error.toStdString());
                std::cout << what << " (after a finished save: refused) done\n";
                continue;
            }
            const QString damaged = QStringLiteral(
                "Seabass can't read the Engine library any more. It is damaged. Seabass can replace it from the backup, but "
                "can't keep a copy of what is there now.");
            check(question == damaged + LosesSince
                          + QStringLiteral("\n\nOne edit that was staged again after the last save is not staged any more. "
                                           "Set it again if you still want it."),
                  what + ": the question: " + question.toStdString() + " / " + error.toStdString());
            session->declineUndoQuestion();
            session->undoLastSaveOverAsked();
            check(!session->writing() && session->canUndo() && !session->interruptedSave() && read(db) == saved,
                  what + ": a no writes nothing, the undo stays on offer");
            const QString asked = undo(session).value("undoQuestion").toString();
            check(asked == damaged + LosesSince, what + ": asked again: " + asked.toStdString());
            if (asked.isEmpty() || !session->canUndo()) {
                // Without a question a yes starts nothing, and there is no end to wait for.
                check(false, what + ": no question to say yes to, the rest is not tried");
                continue;
            }
            finished.clear();
            session->undoLastSaveOverAsked();
            const QVariantMap undone = finishOne(finished);
            check(undone.value("error").toString().isEmpty() && rowsOf(db) == "before " && stick.asBefore() && !session->canUndo(),
                  what + ": yes: undone (" + rowsOf(db) + "): " + undone.value("error").toString().toStdString());
            check(undone.value("notes").toString().contains(QStringLiteral("One file was damaged on the stick (m.db)")),
                  what + ": and says so: " + undone.value("notes").toString().toStdString());
            std::cout << what << " (after a finished save: asked, then replaced) done\n";
        }
        // 35s. As 35r, and written since that save: by a player before it was
        //      damaged, between the question and the yes, or into a log that
        //      does not read. The question says so. Another library with a log
        //      that is as the save left it is not named beside it.
        for (const std::string part : {"written", "after asking", "log", "other log"}) {
            const std::string what = "case 35s, " + part;
            Stick stick(scratch / ("thirty-five-s-" + part.substr(0, 3)));
            LibraryEditSession *session = open(QStringLiteral("lib-s5-35s-") + QString::fromStdString(part), stick);
            const fs::path db = stick.engine / "Database2" / "m.db";
            check(runSql(db, "PRAGMA journal_mode=DELETE; CREATE TABLE t (x TEXT); INSERT INTO t VALUES ('before')"),
                  what + ": a database made");
            write(stick.pioneer / "rekordbox" / "export.pdb", std::string(8192, 'p'));
            if (part == "other log") {
                fs::path beside = stick.standIns[1];
                beside += "-wal";
                write(beside, "frames from before the save\n");
            }
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            pulled = false;
            session->stage(std::make_unique<HalfChange>(QStringLiteral("test:35s"), false, db, stick.files(), false, false));
            session->save();
            check(finishOne(finished).value("error").toString().isEmpty() && session->canUndo(), what + ": saved");
            const fs::file_time_type savedTime = fs::last_write_time(db);
            const QString damaged = QStringLiteral(
                "Seabass can't read the Engine library any more. It is damaged. Seabass can replace it from the backup, but "
                "can't keep a copy of what is there now.");
            const QString changed = QStringLiteral("\n\nThe Engine library was changed after that save, by a player or another program.");
            if (part == "after asking") {
                const testing::ReadStops stops(damage(db));
                const QString first = undo(session).value("undoQuestion").toString();
                check(first == damaged + LosesSince, what + ": asked first: " + first.toStdString());
            }
            fs::path log = db;
            log += "-wal";
            const fs::path &bad = part == "log" ? log : db;
            // The size stays: only the time tells.
            if (part == "log") {
                write(log, std::string(4096, 'w'));
            } else {
                // From the save's own time, not from now: 7 s back from now was
                // that same time where the undo had waited before it asked.
                write(db, read(db));
                fs::last_write_time(db, savedTime - std::chrono::minutes(1));
                check(fs::last_write_time(db) != savedTime, what + ": the other write has a time of its own");
            }
            const std::string there = read(bad);
            const testing::ReadStops stops(damage(bad));
            QString said;
            if (part == "after asking") {
                finished.clear();
                session->undoLastSaveOverAsked();
                said = finishOne(finished).value("undoQuestion").toString();
            } else {
                said = undo(session).value("undoQuestion").toString();
            }
            check(said == damaged + changed + LosesSince, what + ": the question: " + said.toStdString());
            check(read(bad) == there && stick.lines() == std::vector<int>{1, 1, 1} && session->canUndo(),
                  what + ": nothing is written");
            if (part == "other log") {
                continue;
            }
            if (said.isEmpty() || !session->canUndo()) {
                check(false, what + ": no question to say yes to, the rest is not tried");
                continue;
            }
            finished.clear();
            session->undoLastSaveOverAsked();
            const QString error = finishOne(finished).value("error").toString();
            check(error.isEmpty() && rowsOf(db) == "before " && stick.asBefore(), what + ": yes: undone: " + error.toStdString());
            std::cout << what << " (written since a finished save: said) done\n";
        }
        // 35t. As 35r, with m.db damaged only past its first page, its size and
        //      time as the save left them: the first page and the time say
        //      nothing changed, and only the copy the undo makes before it
        //      writes finds the damage (#527). Asked all the same, once: a yes is
        //      not asked again at the second look, yet a library written after
        //      the yes still stops the undo there, which is then no longer
        //      offered. A stick that does not read
        //      elsewhere, or whose backup does not, refuses. A damaged analysis
        //      file is asked about as that, not as a library; outside a test the
        //      first check reads it whole and finds that damage itself (#519),
        //      so that part comes here only through the test's hook. A song the
        //      save imported, damaged in its middle, is the other file the
        //      first check takes by less than all of it (its ends and its time):
        //      asked about as one the undo may remove, then removed.
        for (const std::string part : {"asked", "the stick", "the backup", "written after the yes", "analysis", "a song"}) {
            const std::string what = "case 35t, " + part;
            Stick stick(scratch / ("thirty-five-t-" + part.substr(0, 6)));
            LibraryEditSession *session = open(QStringLiteral("lib-s5-35t-") + QString::fromStdString(part), stick);
            const fs::path db = stick.engine / "Database2" / "m.db";
            // Pages past the first, for damage that leaves the first one whole.
            check(runSql(db, "PRAGMA journal_mode=DELETE; CREATE TABLE t (x TEXT); INSERT INTO t VALUES ('before'); "
                             "CREATE TABLE pad (b BLOB); INSERT INTO pad VALUES (zeroblob(16384))"),
                  what + ": a database made");
            const fs::path pdb = stick.pioneer / "rekordbox" / "export.pdb";
            write(pdb, std::string(8192, 'p'));
            const fs::path analysis = stick.pioneer / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.DAT";
            std::vector<std::string> texts = stick.files();
            if (part == "written after the yes") {
                texts.push_back(pathToUtf8(pdb));  // a library of the save's, compared at the second look
            }
            if (part == "analysis") {
                write(analysis, "analysis\n");
                texts.push_back(pathToUtf8(analysis));
            }
            // Not on the stick before the save, which imports it.
            const fs::path source = scratch / "thirty-five-t-source.mp3";
            const fs::path song = stick.root / "Contents" / "House" / "new.mp3";
            if (part == "a song") {
                write(source, std::string(3 * infrastructure::UndoEndsBytes, 's'));
            }
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            pulled = false;
            if (part == "a song") {
                session->stage(std::make_unique<BulkChange>(std::vector<std::pair<fs::path, fs::path>>{{source, song}},
                                                            std::vector<fs::path>{}, std::string(), texts,
                                                            // As an import does: an undo looks into every library
                                                            // its save did not back up (#640), and these do not read.
                                                            std::vector<std::string>{pathToUtf8(pdb), pathToUtf8(db)}));
            } else {
                session->stage(std::make_unique<HalfChange>(QStringLiteral("test:35t"), false, db, texts, false, false));
            }
            session->save();
            check(finishOne(finished).value("error").toString().isEmpty() && !session->interruptedSave() && session->canUndo(),
                  what + ": saved");
            if (part == "a song") {
                fs::remove(source);
                check(fs::exists(song), what + ": the song imported");
            }
            const std::string savedSong = part == "a song" ? read(song) : std::string();
            const std::string saved = read(db);
            const std::string savedPdb = read(pdb);
            const std::string savedAnalysis = part == "analysis" ? read(analysis) : std::string();
            // The page size, from the header, big-endian at offset 16.
            const std::size_t pageSize = saved.size() > 18
                ? (static_cast<std::size_t>(static_cast<unsigned char>(saved[16])) << 8) | static_cast<unsigned char>(saved[17])
                : 0;
            check(pageSize >= 512 && saved.size() > 3 * pageSize, what + ": m.db has pages past the first ("
                      + std::to_string(saved.size()) + " bytes, pages of " + std::to_string(pageSize) + ")");
            // m.db reads as far as its second page while it holds what the save
            // left; the analysis file not at all. `also` does not read either.
            fs::path also;
            if (part == "the stick") {
                also = pdb;
            }
            std::atomic<bool> armed{false};
            std::atomic<bool> wrote{false};
            const testing::ReadStops stops([&](const fs::path &asked) -> std::optional<std::size_t> {
                std::error_code ec;
                // The song's ends read; between them it does not.
                if (part == "a song") {
                    return fs::equivalent(asked, song, ec) ? std::optional<std::size_t>(3 * infrastructure::UndoEndsBytes / 2)
                                                           : std::nullopt;
                }
                if (part == "analysis") {
                    return fs::equivalent(asked, analysis, ec) && read(analysis) == savedAnalysis ? std::optional<std::size_t>(3)
                                                                                                    : std::nullopt;
                }
                if (fs::equivalent(asked, db, ec) && read(db) == saved) {
                    return 2 * pageSize;
                }
                const bool archive = asked.filename() == "backup.zip";
                if ((!also.empty() && fs::equivalent(asked, also, ec)) || (part == "the backup" && archive)) {
                    return 3;
                }
                // After the yes, as the rest of the stick is read: rekordbox
                // saves to export.pdb (#491).
                if (archive && armed && !wrote.exchange(true)) {
                    write(pdb, savedPdb + "rekordbox saved\n");
                }
                return std::nullopt;
            });
            const QVariantMap first = undo(session);
            const QString question = first.value("undoQuestion").toString();
            const QString error = first.value("error").toString();
            check(read(db) == saved && stick.lines() == std::vector<int>{1, 1, 1}
                      && (part != "analysis" || read(analysis) == savedAnalysis)
                      && (part != "a song" || read(song) == savedSong),
                  what + ": nothing is written before a yes");
            if (part == "the stick" || part == "the backup") {
                check(question.isEmpty() && error.contains(StickFails) && session->canUndo(),
                      what + ": refused: " + question.toStdString() + " / " + error.toStdString());
                std::cout << what << " (damaged past its first page, the stick does not read elsewhere: refused) done\n";
                continue;
            }
            const QString damaged = part == "analysis"
                ? QStringLiteral("Seabass can't read an analysis file any more. It is damaged. Seabass can replace it from the "
                                 "backup, but can't keep a copy of what is there now.")
                : part == "a song"
                ? QStringLiteral("Seabass can't read the file Contents/House/new.mp3 any more. It is damaged. Seabass can "
                                 "replace it from the backup, or remove it if that save added it, but can't keep a copy of "
                                 "what is there now.")
                : QStringLiteral("Seabass can't read the Engine library any more. It is damaged. Seabass can replace it from "
                                 "the backup, but can't keep a copy of what is there now.");
            check(question == damaged + LosesSince, what + ": the question: " + question.toStdString() + " / " + error.toStdString());
            std::cout << what << ": asked: " << question.toStdString() << "\n";
            if (question.isEmpty() || !session->canUndo()) {
                check(false, what + ": no question to say yes to, the rest is not tried");
                continue;
            }
            if (part == "asked") {
                session->declineUndoQuestion();
                session->undoLastSaveOverAsked();
                check(!session->writing() && session->canUndo() && read(db) == saved, what + ": a no writes nothing");
                const QString again = undo(session).value("undoQuestion").toString();
                check(again == damaged + LosesSince, what + ": asked again: " + again.toStdString());
            }
            armed = part == "written after the yes";
            finished.clear();
            session->undoLastSaveOverAsked();
            const QVariantMap undone = finishOne(finished);
            const QString after = undone.value("error").toString();
            if (part == "written after the yes") {
                check(wrote && undone.value("undoQuestion").toString().isEmpty()
                          && after.contains(QStringLiteral("the rekordbox library on USB Stick S5 has changed since that save"))
                          && read(db) == saved && read(pdb) == savedPdb + "rekordbox saved\n" && !session->canUndo(),
                      what + ": stopped at the second look, nothing written, no longer offered: " + undone.value("undoQuestion").toString().toStdString()
                          + " / " + after.toStdString());
                std::cout << what << " (a library written after the yes: stopped) done\n";
                continue;
            }
            check(undone.value("undoQuestion").toString().isEmpty() && after.isEmpty() && rowsOf(db) == "before "
                      && stick.asBefore() && (part != "analysis" || read(analysis) == "analysis\n")
                      && (part != "a song" || !fs::exists(song)) && !session->canUndo(),
                  what + ": yes: undone, not asked again: " + undone.value("undoQuestion").toString().toStdString() + " / "
                      + after.toStdString());
            check(undone.value("notes").toString().contains(part == "analysis" ? QStringLiteral("One file was damaged on the stick (ANLZ0000.DAT)")
                                                            : part == "a song"   ? QStringLiteral("One file was damaged on the stick (new.mp3)")
                                                                                 : QStringLiteral("One file was damaged on the stick (m.db)")),
                  what + ": and says so: " + undone.value("notes").toString().toStdString());
            std::cout << what << " (damaged past its first page after a finished save: asked, then replaced) done\n";
        }
        // 35b. Another file does not read either, a catalog or the backup
        //      itself: the stick, not the file. Nothing asked, nothing
        //      written. The same when that shows only after the yes.
        for (const bool archive : {false, true}) {
            for (const bool afterTheYes : {false, true}) {
                const std::string what = std::string("case 35b, ") + (archive ? "the backup" : "export.pdb")
                    + (afterTheYes ? ", after the yes" : "");
                const std::string id = std::string("35b") + (archive ? "-archive" : "") + (afterTheYes ? "-yes" : "");
                Stick stick(scratch / ("thirty-five-" + id));
                LibraryEditSession *session = open(QStringLiteral("lib-s5-") + QString::fromStdString(id), stick);
                const fs::path db = withDatabase(session, stick, what);
                const std::string cut = read(db);
                const std::vector<std::string> noted = notedRecords(stick);
                check(!noted.empty(), what + ": the save noted its records");
                const fs::path also = archive && !noted.empty()
                    ? stick.root / "Seabass" / "backups" / pathFromUtf8(noted.front()) / "backup.zip"
                    : stick.pioneer / "rekordbox" / "export.pdb";
                std::optional<testing::ReadStops> stops;
                if (afterTheYes) {
                    stops.emplace(damage(db));
                    const QString asked = undo(session).value("undoQuestion").toString();
                    check(asked == EngineDamaged + LosesSince, what + ": asked first: " + asked.toStdString());
                    stops.reset();
                }
                stops.emplace(damage(db, also));
                QSignalSpy finished(session, &LibraryEditSession::saveFinished);
                if (afterTheYes) {
                    session->undoLastSaveOverAsked();
                } else {
                    session->undoLastSave();
                }
                const QVariantMap refused = finishOne(finished);
                check(refused.value("undoQuestion").toString().isEmpty() && refused.value("error").toString().contains(StickFails),
                      what + ": told to check the stick: " + refused.value("undoQuestion").toString().toStdString() + " / "
                          + refused.value("error").toString().toStdString());
                check(read(db) == cut && stick.lines() == std::vector<int>{1, 0, 0} && session->canUndo()
                          && notedRecords(stick) == noted,
                      what + ": nothing is written, the undo stays on offer");
                std::cout << what << " (the stick does not read elsewhere: nothing written) done\n";
            }
        }
        // 35g. Two libraries of the save do not read, and none other is there:
        //      the stick, for Save and for Undo alike.
        {
            Stick stick(scratch / "thirty-five-g");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-35g"), stick);
            const fs::path db = stick.engine / "Database2" / "m.db";
            const fs::path one = stick.pioneer / "rekordbox" / "exportLibrary.db";
            check(runSql(db, "PRAGMA journal_mode=DELETE; CREATE TABLE t (x TEXT); INSERT INTO t VALUES ('before')"),
                  "case 35g: a database made");
            write(one, std::string(8192, 'o'));
            std::vector<std::string> texts = stick.files();
            texts.push_back(pathToUtf8(one));
            cutOff(session, std::make_unique<HalfChange>(QStringLiteral("test:35g"), false, db, texts, false, false),
                   "stand-in-onelibrary", "case 35g");
            const std::string cut = read(db);
            const std::string cutOne = read(one);
            const testing::ReadStops stops([db, one](const fs::path &asked) -> std::optional<std::size_t> {
                std::error_code ec;
                return fs::equivalent(asked, db, ec) || fs::equivalent(asked, one, ec) ? std::optional<std::size_t>(3)
                                                                                       : std::nullopt;
            });
            const QString both = QStringLiteral("Seabass can't read the rekordbox and Engine libraries on USB Stick S5, so "
                                                "the stick itself may be failing or not plugged in properly. Nothing was changed.");
            const QVariantMap refused = undo(session);
            check(refused.value("undoQuestion").toString().isEmpty() && refused.value("error").toString().contains(both)
                      && session->canUndo(),
                  "case 35g: Undo: the stick: " + refused.value("undoQuestion").toString().toStdString() + " / "
                      + refused.value("error").toString().toStdString());
            // Folders where their logs would be: Save cannot copy them to check.
            for (const fs::path &file : {db, one}) {
                fs::create_directories(pathFromUtf8(pathToUtf8(file) + "-wal"));
            }
            session->stage(std::make_unique<LineChange>(stick.files(), false, "the next save\n", QStringLiteral("test:35g-next")));
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->save();
            const QString error = finishOne(finished).value("error").toString();
            check(error.startsWith(QStringLiteral("The last save to USB Stick S5 did not finish. Seabass can't read the rekordbox "
                                                  "and Engine libraries on it, so the stick itself may be failing")),
                  "case 35g: Save: the stick: " + error.toStdString());
            check(read(db) == cut && read(one) == cutOne && stick.lines("the next save\n") == std::vector<int>{0, 0, 0},
                  "case 35g: nothing is written");
            session->discard();
            std::cout << "case 35g (two libraries do not read: the stick) done\n";
        }
        // 35h. Analysis files do not read: named as that, not as the rekordbox
        //      library, whose doubt is said beside them. With a song, all of
        //      them are counted.
        for (const auto &[damagedFiles, song] : {std::pair{1, false}, {2, false}, {2, true}}) {
            const std::string what = "case 35h, " + std::to_string(damagedFiles) + (song ? " and a song" : "");
            Stick stick(scratch / ("thirty-five-h-" + std::to_string(damagedFiles) + (song ? "-song" : "")));
            LibraryEditSession *session = open(QStringLiteral("lib-s5-35h-%1-%2").arg(damagedFiles).arg(song), stick);
            std::vector<fs::path> analysis;
            std::vector<std::string> files = stick.files();
            for (int i = 0; i < damagedFiles; ++i) {
                analysis.push_back(stick.pioneer / "USBANLZ" / "P001" / ("0000000" + std::to_string(i)) / "ANLZ0000.DAT");
                write(analysis.back(), "analysis\n");
                files.push_back(pathToUtf8(analysis.back()));
            }
            if (song) {
                analysis.push_back(stick.root / "Contents" / "song.mp3");
                write(analysis.back(), "a song\n");
                files.insert(files.begin(), pathToUtf8(analysis.back()));
            }
            cutOff(session, std::make_unique<LineChange>(files, false), "stand-in-onelibrary", what);
            write(stick.standIns[0], "another program's\n");
            const testing::ReadStops stops([&analysis](const fs::path &asked) -> std::optional<std::size_t> {
                std::error_code ec;
                const bool bad = std::any_of(analysis.begin(), analysis.end(),
                                             [&](const fs::path &file) { return fs::equivalent(asked, file, ec); });
                return bad ? std::optional<std::size_t>(3) : std::nullopt;
            });
            const QString asked = undo(session).value("undoQuestion").toString();
            const QString them = damagedFiles == 1 ? QStringLiteral("it") : QStringLiteral("them");
            check(asked
                      == QStringLiteral("Seabass can't read %1 any more. The interrupted save may have damaged %2. Seabass can "
                                        "replace %2 from the backup, but can't keep a copy of what is there now.\n\nSeabass "
                                        "can't tell whether this was changed: the rekordbox library.")
                                 .arg(song                ? QStringLiteral("the file Contents/song.mp3 and 2 other files")
                                          : damagedFiles == 1 ? QStringLiteral("an analysis file")
                                                              : QStringLiteral("2 analysis files"),
                                      them)
                             + LosesSince,
                  what + ": " + asked.toStdString());
            std::cout << what << " (damaged analysis files: named as that) done\n";
        }
        // 35i. A log with content beside the database: the database does not
        //      read, or the log does not. One question, and neither log is left
        //      beside what is put back.
        for (const std::string log : {"-wal", "-journal"}) {
            for (const bool logDamaged : {false, true}) {
                const std::string what = "case 35i, " + log + (logDamaged ? ", the log" : ", the database");
                const std::string id = "35i" + log + (logDamaged ? "-log" : "");
                Stick stick(scratch / ("thirty-five-" + id));
                LibraryEditSession *session = open(QStringLiteral("lib-s5-") + QString::fromStdString(id), stick);
                const fs::path db = withDatabase(session, stick, what);
                const fs::path beside = pathFromUtf8(pathToUtf8(db) + log);
                // A -journal counts only when it starts as SQLite writes it.
                write(beside, "\xd9\xd5\x05\xf9\x20\xa1\x63\xd7" + std::string(4088, 'j'));
                const std::string cut = read(db);
                const testing::ReadStops stops(damage(logDamaged ? beside : db));
                const QVariantMap first = undo(session);
                const QString asked = first.value("undoQuestion").toString();
                check(logDamaged ? asked.startsWith(EngineDamaged) && asked.endsWith(LosesSince) : asked == EngineDamaged + LosesSince,
                      what + ": asked: " + asked.toStdString() + " / " + first.value("error").toString().toStdString());
                check(read(db) == cut && fs::exists(beside), what + ": nothing is written before the yes");
                QSignalSpy finished(session, &LibraryEditSession::saveFinished);
                session->undoLastSaveOverAsked();
                const QString error = finishOne(finished).value("error").toString();
                check(error.isEmpty() && !fs::exists(beside) && rowsOf(db) == "before " && stick.asBefore(),
                      what + ": yes: undone (" + rowsOf(db) + "): " + error.toStdString());
                std::cout << what << " (a database and its log) done\n";
            }
        }
        // 35j. It reads again after the yes: that yes was for a file that did
        //      not, so nothing is replaced on it, and it is asked about anew.
        {
            Stick stick(scratch / "thirty-five-j");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-35j"), stick);
            const fs::path db = withDatabase(session, stick, "case 35j");
            const std::string cut = read(db);
            std::optional<testing::ReadStops> stops;
            stops.emplace(damage(db));
            check(undo(session).value("undoQuestion").toString() == EngineDamaged + LosesSince, "case 35j: asked");
            stops.reset();
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->undoLastSaveOverAsked();
            const QVariantMap again = finishOne(finished);
            const QString asked = again.value("undoQuestion").toString();
            check(!asked.isEmpty() && !asked.contains(QStringLiteral("can't read")) && read(db) == cut
                      && stick.lines() == std::vector<int>{1, 0, 0},
                  "case 35j: asked again, nothing written: " + asked.toStdString() + " / "
                      + again.value("error").toString().toStdString());
            std::cout << "case 35j (readable again after the yes: asked again) done\n";
        }
        // 35k. It stops reading only when the undo makes its own copy of it,
        //      after a yes to a file that did read: nothing is replaced, and
        //      the next press asks.
        {
            Stick stick(scratch / "thirty-five-k");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-35k"), stick);
            const fs::path db = withDatabase(session, stick, "case 35k");
            const std::string cut = read(db);
            bool copying = false;
            const testing::ReadStops stops([&, stop = damage(db)](const fs::path &asked) -> std::optional<std::size_t> {
                for (const auto &entry : fs::directory_iterator(stick.root / "Seabass" / "backups")) {
                    copying = copying || pathToUtf8(entry.path().filename()).ends_with("-pre-restore");
                }
                return copying ? stop(asked) : std::nullopt;
            });
            const QString doubt = undo(session).value("undoQuestion").toString();
            check(!copying && !doubt.isEmpty() && !doubt.contains(QStringLiteral("can't read")),
                  "case 35k: asked while it reads: " + doubt.toStdString());
            QSignalSpy stopped(session, &LibraryEditSession::saveFinished);
            session->undoLastSaveOverAsked();
            const QVariantMap first = finishOne(stopped);
            const QString error = first.value("error").toString();
            check(copying && first.value("undoQuestion").toString().isEmpty()
                      && error.contains(QStringLiteral("Undo Last Save stopped: Seabass can't read the Engine library any more. "
                                                       "Nothing was changed. Press Undo Last Save again: Seabass then asks "
                                                       "before it replaces what it can't read.")),
                  "case 35k: stopped: " + error.toStdString());
            check(read(db) == cut && stick.lines() == std::vector<int>{1, 0, 0} && session->canUndo(),
                  "case 35k: nothing is replaced, the undo stays on offer");
            const QString asked = undo(session).value("undoQuestion").toString();
            check(asked.startsWith(QStringLiteral("Seabass can't read the Engine library any more.")) && read(db) == cut,
                  "case 35k: the next press asks: " + asked.toStdString());
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->undoLastSaveOverAsked();
            const QString undone = finishOne(finished).value("error").toString();
            check(undone.isEmpty() && rowsOf(db) == "before " && stick.asBefore(),
                  "case 35k: yes: undone (" + rowsOf(db) + "): " + undone.toStdString());
            std::cout << "case 35k (damaged while the undo copies it: nothing replaced, then asked) done\n";
        }
        // 35c. A guard, green without #428 too: Undo refused with the same
        //      words before.
        //      Held open by another program is not damaged: refused as ever.
        //      It is held from the failed read on, so that the question of
        //      damage is what is asked.
        {
            Stick stick(scratch / "thirty-five-c");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-35c"), stick);
            const fs::path db = withDatabase(session, stick, "case 35c");
            const std::string cut = read(db);
            bool held = false;
            const testing::ReadStops stops([&held, stop = damage(db)](const fs::path &asked) {
                const auto at = stop(asked);
                held = held || at;
                return at;
            });
            infrastructure::fileIsUnreadableForTesting() = [&](const std::string &path) {
                return pathFromUtf8(path).filename() == "m.db" && held;
            };
            const QVariantMap refused = undo(session);
            infrastructure::fileIsUnreadableForTesting() = nullptr;
            check(refused.value("undoQuestion").toString().isEmpty()
                      && refused.value("error").toString().contains(QStringLiteral("Close any program that may have it open"))
                      && read(db) == cut && session->canUndo(),
                  "case 35c: refused, not asked: " + refused.value("undoQuestion").toString().toStdString() + " / "
                      + refused.value("error").toString().toStdString());
            std::cout << "case 35c (a database another program holds: not damaged) done\n";
        }
        // 35e. The undo stops halfway, after it replaced the damaged file:
        //      the note and the records are there, the person is told to
        //      press Undo Last Save again, and that undoes it.
        {
            Stick stick(scratch / "thirty-five-e");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-35e"), stick);
            const fs::path db = withDatabase(session, stick, "case 35e");
            const std::string cut = read(db);
            const std::vector<std::string> noted = notedRecords(stick);
            const testing::ReadStops stops(damage(db));
            check(!undo(session).value("undoQuestion").toString().isEmpty(), "case 35e: asked");
            infrastructure::setDurableStepFailureForTests([](const std::string &path, infrastructure::DurableStep) {
                if (path.find("stand-in") != std::string::npos && path.find("/Seabass/") == std::string::npos) {
                    pulled = true;
                }
                return pulled ? EIO : 0;
            });
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->undoLastSaveOverAsked();
            const QString stopped = finishOne(finished).value("error").toString();
            infrastructure::setDurableStepFailureForTests(
                [](const std::string &, infrastructure::DurableStep) { return pulled ? EIO : 0; });
            session->setStickPresent(false, QStringLiteral("hardware"));
            pulled = false;
            session->setStickPresent(true, QStringLiteral("hardware"));
            check(read(db) != cut && stick.lines() == std::vector<int>{1, 0, 0},
                  "case 35e: stopped after the database was replaced");
            check(stopped.contains(QStringLiteral("press Undo Last Save again")),
                  "case 35e: told to press it again: " + stopped.toStdString());
            const infrastructure::backup::FilesystemBackupStore store(pathToUtf8(stick.root / "Seabass" / "backups"));
            check(!noted.empty() && notedRecords(stick) == noted
                      && std::all_of(noted.begin(), noted.end(), [&](const std::string &id) { return store.isRestorable(id); })
                      && session->canUndo(),
                  "case 35e: the note and its records are still there");
            const QString error = undoAnsweringYes(session).value("error").toString();
            check(error.isEmpty() && rowsOf(db) == "before " && stick.asBefore(),
                  "case 35e: pressed again, undone (" + rowsOf(db) + "): " + error.toStdString());
            std::cout << "case 35e (stopped after a damaged file was replaced: pressed again, undone) done\n";
        }
        // 35l. As on a stick with FAT: the time of a file written a moment ago,
        //      or one ahead of the clock, may hide a write, and what it holds
        //      can't be read. The undo waits before it asks, once for all of
        //      them, and the yes goes through without another wait (#517).
        const auto waits = [](const Stick &stick) {
            std::vector<std::string> lines;
            for (const auto &entry : fs::recursive_directory_iterator(stick.root)) {
                if (entry.path().filename() == "seabass.log") {
                    std::istringstream log(read(entry.path()));
                    for (std::string line; std::getline(log, line);) {
                        if (line.find("undo: waited ") != std::string::npos) {
                            lines.push_back(line.substr(line.find("undo: waited ")));
                        }
                    }
                }
            }
            return lines;
        };
        const auto writtenNow = [](const fs::path &file) { fs::last_write_time(file, fs::file_time_type::clock::now()); };
        for (const auto ahead : {std::chrono::seconds(0), std::chrono::seconds(3600)}) {
            // The database, the database beside a log, beside one SQLite could
            // settle into it (which would give it a new time), the log, and both.
            for (const std::string which : {"db", "db-beside-log", "db-beside-good-log", "log", "both"}) {
                const std::string id = "35l-" + which + (ahead.count() ? "-ahead" : "");
                const std::string what = "case " + id;
                Stick stick(scratch / ("thirty-five-" + id));
                LibraryEditSession *session = open(QStringLiteral("lib-s5-") + QString::fromStdString(id), stick);
                const fs::path db = withDatabase(session, stick, what);
                const fs::path wal = pathFromUtf8(pathToUtf8(db) + "-wal");
                const bool goodLog = which == "db-beside-good-log";
                if (goodLog) {
                    check(runSqlLeavingWal(db, "PRAGMA journal_mode=WAL; INSERT INTO t VALUES ('theirs')") && fs::file_size(wal) > 0,
                          what + ": a commit in the log");
                } else if (which != "db") {
                    write(wal, std::string(4096, 'w'));
                    writtenNow(wal);
                }
                writtenNow(db);
                const SteppedTimes times(ahead);
                std::vector<std::function<std::optional<std::size_t>(const fs::path &)>> bad;
                if (goodLog) {
                    // Also once the log is settled into it.
                    bad.push_back([db](const fs::path &asked) -> std::optional<std::size_t> {
                        std::error_code ec;
                        const std::string holds = fs::equivalent(asked, db, ec) ? read(db) : std::string();
                        const bool notPutBack = holds.find("test:35") != std::string::npos || holds.find("theirs") != std::string::npos;
                        return notPutBack ? std::optional<std::size_t>(3) : std::nullopt;
                    });
                } else if (which != "log") {
                    bad.push_back(damage(db));
                }
                if (which == "log" || which == "both") {
                    bad.push_back(damage(wal));
                }
                const testing::ReadStops stops([&](const fs::path &asked) -> std::optional<std::size_t> {
                    for (const auto &one : bad) {
                        if (const auto at = fs::exists(asked) ? one(asked) : std::nullopt) {
                            return at;
                        }
                    }
                    return std::nullopt;
                });
                QElapsedTimer took;
                took.start();
                const QVariantMap first = undo(session);
                const qint64 untilAsked = took.elapsed();
                check(first.value("undoQuestion").toString().startsWith(EngineDamaged),
                      what + ": asked: " + first.value("undoQuestion").toString().toStdString() + " / "
                          + first.value("error").toString().toStdString());
                check(untilAsked >= (ahead.count() ? 4000 : 1500), what + ": after a wait (" + std::to_string(untilAsked) + " ms)");
                QSignalSpy finished(session, &LibraryEditSession::saveFinished);
                session->undoLastSaveOverAsked();
                const QVariantMap undone = finishOne(finished);
                check(undone.value("error").toString().isEmpty() && undone.value("undoQuestion").toString().isEmpty()
                          && !fs::exists(wal) && rowsOf(db) == "before " && stick.asBefore(),
                      what + ": yes: undone (" + rowsOf(db) + "): " + undone.value("error").toString().toStdString());
                const auto waited = waits(stick);
                check(waited.size() == 1 && waited.front().find(which == "both" ? " 2 file(s)" : " 1 file(s)") != std::string::npos
                          && waited.front().find("in vain") == std::string::npos && std::stoll(waited.front().substr(13)) < 8000,
                      what + ": one wait, before the question: "
                          + (waited.empty() ? "none" : std::to_string(waited.size()) + ", " + waited.front()));
                std::cout << what << " (a time that may hide a write: waited, asked, undone) done\n";
            }
        }
        // 35m. What reads is not waited for.
        {
            Stick stick(scratch / "thirty-five-m");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-35m"), stick);
            const fs::path db = withDatabase(session, stick, "case 35m");
            writtenNow(db);
            const SteppedTimes times(std::chrono::seconds(3600));
            const QString error = undoAnsweringYes(session).value("error").toString();
            check(error.isEmpty() && rowsOf(db) == "before " && stick.asBefore() && waits(stick).empty(),
                  "case 35m: undone without a wait: " + error.toStdString());
            std::cout << "case 35m (a library that reads: no wait) done\n";
        }
        // 35n. Written by another program while the undo waits: asked about as
        //      it is then. Written after that, before the yes: asked again.
        {
            Stick stick(scratch / "thirty-five-n");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-35n"), stick);
            const fs::path db = withDatabase(session, stick, "case 35n");
            writtenNow(db);
            const SteppedTimes times(std::chrono::seconds(3600));
            const std::string before = read(db);
            const testing::ReadStops stops([&](const fs::path &asked) -> std::optional<std::size_t> {
                std::error_code ec;
                const bool bad = fs::equivalent(asked, db, ec) && (read(db) == before || read(db).starts_with("theirs"));
                return bad ? std::optional<std::size_t>(3) : std::nullopt;
            });
            QTimer::singleShot(1500, [&] { write(db, "theirs, while it waits"); });
            QString asked = undo(session).value("undoQuestion").toString();
            const auto first = waits(stick);
            check(asked == EngineDamaged + LosesSince && read(db) == "theirs, while it waits" && first.size() == 2
                      && first.front().find("written meanwhile") != std::string::npos,
                  "case 35n: asked about what is there now: " + asked.toStdString() + ", " + std::to_string(first.size()) + " wait(s)");
            write(db, "theirs, before the yes");
            QSignalSpy again(session, &LibraryEditSession::saveFinished);
            session->undoLastSaveOverAsked();
            asked = finishOne(again).value("undoQuestion").toString();
            check(asked == EngineDamaged + LosesSince && read(db) == "theirs, before the yes" && waits(stick).size() == 3,
                  "case 35n: asked again: " + asked.toStdString());
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->undoLastSaveOverAsked();
            const QString error = finishOne(finished).value("error").toString();
            check(error.isEmpty() && rowsOf(db) == "before " && waits(stick).size() == 3, "case 35n: yes: undone: " + error.toStdString());
            std::cout << "case 35n (written while it waits, and before the yes) done\n";
        }
        // 35o. Cancel ends the wait, and so does a pulled stick.
        for (const bool pullIt : {false, true}) {
            const std::string what = std::string("case 35o, ") + (pullIt ? "pulled" : "cancelled");
            Stick stick(scratch / (pullIt ? "thirty-five-o-pulled" : "thirty-five-o"), pullIt ? Pullable::Yes : Pullable::No);
            LibraryEditSession *session = open(pullIt ? QStringLiteral("lib-s5-35o-pulled") : QStringLiteral("lib-s5-35o"), stick);
            const fs::path db = withDatabase(session, stick, what);
            const std::string cut = read(db);
            const SteppedTimes times(std::chrono::seconds(3600));
            const testing::ReadStops stops(damage(db));
            QTimer::singleShot(1500, [&] {
                if (pullIt) {
                    pull(stick.root);
                } else {
                    session->cancelWrite();
                }
            });
            QElapsedTimer took;
            took.start();
            const QVariantMap ended = undo(session);
            const qint64 ms = took.elapsed();
            if (pullIt) {
                putBack(stick.root);
            }
            const QString error = ended.value("error").toString();
            check(ended.value("undoQuestion").toString().isEmpty() && ms < 4000
                      && error.contains(pullIt ? QStringLiteral("check that the stick is plugged in and press Undo Last Save again")
                                               : QStringLiteral("was cancelled while it checked the stick")),
                  what + ": the wait ended (" + std::to_string(ms) + " ms): " + error.toStdString());
            check(read(db) == cut && session->canUndo(), what + ": nothing is written, the undo stays on offer");
            std::cout << what << " (the wait ended) done\n";
        }
        // 35p. The clock comes to the file's time: before the yes it is asked
        //      about anew; while the undo writes, nothing is put over it, and
        //      the person is told what to do.
        for (const bool whileItWrites : {false, true}) {
            const std::string what = std::string("case 35p, ") + (whileItWrites ? "while it writes" : "before the yes");
            Stick stick(scratch / (whileItWrites ? "thirty-five-p-writes" : "thirty-five-p"));
            LibraryEditSession *session =
                open(whileItWrites ? QStringLiteral("lib-s5-35p-writes") : QStringLiteral("lib-s5-35p"), stick);
            const fs::path db = withDatabase(session, stick, what);
            const std::string cut = read(db);
            const SteppedTimes times(std::chrono::seconds(3600));
            const testing::ReadStops stops(damage(db));
            check(undo(session).value("undoQuestion").toString() == EngineDamaged + LosesSince, what + ": asked");
            const auto written = fs::last_write_time(db);
            const auto clockComes = [&] {
                times.clockGoesAhead(std::chrono::seconds(3600)
                                     - std::chrono::duration_cast<std::chrono::seconds>(fs::file_time_type::clock::now() - written));
            };
            if (whileItWrites) {
                infrastructure::backup::FilesystemBackupStore::setBeforeSettleForTesting([&](const std::string &) { clockComes(); });
            } else {
                clockComes();
            }
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->undoLastSaveOverAsked();
            const QVariantMap second = finishOne(finished);
            infrastructure::backup::FilesystemBackupStore::setBeforeSettleForTesting({});
            const QString error = second.value("error").toString();
            check(read(db) == cut && session->canUndo(), what + ": the database stays as it is");
            if (whileItWrites) {
                check(error.contains(QStringLiteral("the Engine library could not be put back: Seabass could not check it for "
                                                    "changes first."))
                          && error.contains(QStringLiteral("Wait a few seconds, then press Undo Last Save again. If this comes "
                                                           "back, check the stick for errors.")),
                      what + ": said, with what to do: " + error.toStdString());
            } else {
                check(second.value("undoQuestion").toString() == EngineDamaged + LosesSince,
                      what + ": asked again: " + second.value("undoQuestion").toString().toStdString() + " / " + error.toStdString());
            }
            const QString undone = undoAnsweringYes(session).value("error").toString();
            check(undone.isEmpty() && rowsOf(db) == "before " && stick.asBefore(), what + ": then undone: " + undone.toStdString());
            std::cout << what << " (the clock comes to the file's time) done\n";
        }
        // 35q. Something goes on writing it: the wait ends, and says what to do.
        {
            Stick stick(scratch / "thirty-five-q");
            LibraryEditSession *session = open(QStringLiteral("lib-s5-35q"), stick);
            const fs::path db = withDatabase(session, stick, "case 35q");
            const SteppedTimes times(std::chrono::seconds(0));
            const testing::ReadStops stops(damage(db));
            QTimer writer;
            QObject::connect(&writer, &QTimer::timeout, [&] { writtenNow(db); });
            writer.start(500);
            QElapsedTimer took;
            took.start();
            const QVariantMap refused = undo(session);
            const qint64 ms = took.elapsed();
            writer.stop();
            check(ms > 14000 && ms < 60000, "case 35q: the wait ends (" + std::to_string(ms) + " ms)");
            check(refused.value("undoQuestion").toString().isEmpty()
                      && refused.value("error").toString().contains(QStringLiteral(
                          "Undo Last Save did not restore anything: Seabass can't read the Engine library on USB Stick S5, and can't "
                          "tell yet whether another program is still writing there. Close any program that uses the stick, wait a "
                          "few seconds, then press Undo Last Save again."))
                      && session->canUndo(),
                  "case 35q: refused: " + refused.value("undoQuestion").toString().toStdString() + " / "
                      + refused.value("error").toString().toStdString());
            const QString error = undoAnsweringYes(session).value("error").toString();
            check(error.isEmpty() && rowsOf(db) == "before " && stick.asBefore(), "case 35q: then undone: " + error.toStdString());
            std::cout << "case 35q (written on and on: refused, then undone) done\n";
        }
    }

    // ---- 36. A plain undo releases the records it undid, short of room (#428) ----------------------------
    if (runs(2, "36")) {
        seabass::infrastructure::backup::StickSpace space;
        space.capacityBytes = std::uint64_t{64} << 30;
        space.freeBytes = std::uint64_t{60} << 30;
        seabass::gui::SaveContext::setDefaultMeasuredSpaceForTesting(space);
        Stick stick(scratch / "thirty-six");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-36"), stick);
        // Two halves, for a save with two records.
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulled = false;
        session->stage(std::make_unique<LineChange>(stick.files(), false, Line, QStringLiteral("test:first")));
        session->stage(std::make_unique<LineChange>(stick.files(), false, "the tree edit\n", QStringLiteral("test:tree"), true));
        session->save();
        const QString saved = finishOne(finished).value("error").toString();
        check(saved.isEmpty() && session->canUndo(), "case 36: saved: " + saved.toStdString());
        space.freeBytes = 1;
        seabass::gui::SaveContext::setDefaultMeasuredSpaceForTesting(space);
        // The stick as a pull after the first record leaves it.
        Stick after(scratch / "thirty-six-pulled");
        std::vector<std::string> released;
        std::size_t left = 0;
        infrastructure::backup::FilesystemBackupStore::setAfterReleaseForTesting([&](const std::string &id) {
            released.push_back(id);
            if (released.size() > 1) {
                return;
            }
            const fs::path from = stick.root / "Seabass" / "backups";
            const fs::path to = after.root / "Seabass" / "backups";
            fs::create_directories(to);
            for (const auto &entry : fs::directory_iterator(from)) {
                if (entry.is_directory()) {
                    fs::copy(entry.path(), to / entry.path().filename(), fs::copy_options::recursive);
                    ++left;
                }
            }
            const fs::path note = infrastructure::backup::interruptedSaveNote(pathToUtf8(from));
            if (fs::exists(note)) {
                fs::copy_file(note, to / note.filename());
            }
        });
        const QString undone = undo(session).value("error").toString();
        infrastructure::backup::FilesystemBackupStore::setAfterReleaseForTesting({});
        seabass::gui::SaveContext::setDefaultMeasuredSpaceForTesting(std::nullopt);
        check(undone.isEmpty() && stick.asBefore() && !session->canUndo(), "case 36: undone: " + undone.toStdString());
        check(released.size() == 1 && left > 0, "case 36: one of the undone records is released, the newest stays ("
                                                    + std::to_string(released.size()) + ")");
        LibraryEditSession *later = open(QStringLiteral("lib-s5-36-later"), after);
        check(!later->canUndo() && !later->interruptedSave(),
              "case 36: pulled between the two, no Undo Last Save is offered that lacks a record");
        std::cout << "case 36 (an undo short of room takes the note away before the records) done\n";

        // And when it is not known to be off the stick, no record goes.
        space.freeBytes = std::uint64_t{60} << 30;
        seabass::gui::SaveContext::setDefaultMeasuredSpaceForTesting(space);
        QSignalSpy again(session, &LibraryEditSession::saveFinished);
        session->stage(std::make_unique<LineChange>(stick.files(), false, Line, QStringLiteral("test:first")));
        session->stage(std::make_unique<LineChange>(stick.files(), false, "the tree edit\n", QStringLiteral("test:tree"), true));
        session->save();
        check(finishOne(again).value("error").toString().isEmpty() && session->canUndo(), "case 36: saved again");
        space.freeBytes = 1;
        seabass::gui::SaveContext::setDefaultMeasuredSpaceForTesting(space);
        released.clear();
        infrastructure::backup::FilesystemBackupStore::setAfterReleaseForTesting(
            [&](const std::string &id) { released.push_back(id); });
        const fs::path note = infrastructure::backup::interruptedSaveNote(pathToUtf8(stick.root / "Seabass" / "backups"));
        bool noted = false;
        bool failed = false;
        infrastructure::setDirectorySyncFailureForTests([&](const std::string &folder) -> std::error_code {
            noted = noted || fs::exists(note);
            if (!noted || fs::exists(note) || pathFromUtf8(folder) != note.parent_path()) {
                return {};
            }
            failed = true;
            return std::make_error_code(std::errc::io_error);
        });
        const QString undoneAgain = undo(session).value("error").toString();
        infrastructure::setDirectorySyncFailureForTests({});
        infrastructure::backup::FilesystemBackupStore::setAfterReleaseForTesting({});
        seabass::gui::SaveContext::setDefaultMeasuredSpaceForTesting(std::nullopt);
        check(failed && undoneAgain.isEmpty() && stick.asBefore() && released.empty(),
              "case 36: the note's removal not flushed: undone, and no record released (" + std::to_string(released.size())
                  + "): " + undoneAgain.toStdString());
        std::cout << "case 36b (the note may still be there: no record goes) done\n";
    }

    // ---- 37. A save in two halves over a torn note, short of room: neither deletes a backup (#428) --------
    for (const bool cutOff : {false, true}) {
        if (!runs(2, "37")) {
            break;
        }
        const std::string c37 = cutOff ? "case 37b" : "case 37";
        seabass::infrastructure::backup::StickSpace space;
        space.capacityBytes = std::uint64_t{64} << 30;
        space.freeBytes = 1;
        seabass::gui::SaveContext::setDefaultMeasuredSpaceForTesting(space);
        Stick stick(scratch / (cutOff ? "thirty-seven-b" : "thirty-seven"));
        LibraryEditSession *session = open(cutOff ? QStringLiteral("lib-s5-37b") : QStringLiteral("lib-s5-37"), stick);
        const std::string backups = pathToUtf8(stick.root / "Seabass" / "backups");
        infrastructure::backup::FilesystemBackupStore store(backups);
        const std::string unfinished = store.backup(stick.files(), "an-unfinished-save").id;
        write(infrastructure::backup::interruptedSaveNote(backups), unfinished.substr(0, 8));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulled = false;
        session->stage(std::make_unique<LineChange>(stick.files(), false, Line, QStringLiteral("test:first")));
        session->stage(std::make_unique<LineChange>(stick.files(), cutOff, "the tree edit\n", QStringLiteral("test:tree"), true));
        session->save();
        QString error = finishOne(finished).value("error").toString();
        if (cutOff) {
            check(!error.isEmpty() && session->pendingCount() == 1, c37 + ": the second half is cut off");
            session->setStickPresent(false, QStringLiteral("hardware"));
            pulled = false;
            session->setStickPresent(true, QStringLiteral("hardware"));
            error = carryOn(session).value("error").toString();
        }
        seabass::gui::SaveContext::setDefaultMeasuredSpaceForTesting(std::nullopt);
        check(error.isEmpty() && session->pendingCount() == 0
                  && stick.lines("the tree edit\n") == std::vector<int>{1, 1, 1},
              c37 + ": both halves saved: " + error.toStdString());
        check(store.isRestorable(unfinished), c37 + ": the earlier unfinished save's backup is still there");
        std::cout << c37 << (cutOff ? " (and carried on)" : " (two halves over a torn note)") << " done\n";
    }

    // ---- 38. A look at the stick before the save that throws (#443) ---------------------------------------
    // Nothing has landed when beforeSave() runs: an error there ends the
    // save as a plain failure with its message, a cancel as a cancel. Not
    // a save stopped nobody knows where: the stick byte for byte as it
    // was, its backups and note included, nothing interrupted, the changes
    // still staged, and Undo Last Save still takes back the save before.
    if (runs(2, "38")) {
        Stick stick(scratch / "thirty-eight");
        LibraryEditSession *session = open(QStringLiteral("lib-s5-38"), stick);
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        pulled = false;
        session->stage(std::make_unique<LineChange>(stick.files(), false));
        session->save();
        const QString saved = finishOne(finished).value("error").toString();
        check(saved.isEmpty() && session->canUndo() && stick.lines() == std::vector<int>{1, 1, 1},
              "case 38: the first save: " + saved.toStdString());
        // Every file on the stick but its log, which says what happened.
        const auto files = [&] {
            std::map<std::string, std::string> out;
            for (const auto &entry : fs::recursive_directory_iterator(stick.root)) {
                if (entry.is_regular_file() && entry.path().filename() != "seabass.log") {
                    out[pathToUtf8(fs::relative(entry.path(), stick.root))] = read(entry.path());
                }
            }
            return out;
        };
        const auto before = files();
        for (const bool cancel : {false, true}) {
            const std::string c38 = cancel ? "case 38b" : "case 38";
            session->stage(std::make_unique<LookThrowsChange>(stick.files(), cancel));
            session->stage(std::make_unique<LineChange>(stick.files(), false, "the second save\n", QStringLiteral("test:second")));
            session->save();
            const QVariantMap summary = finishOne(finished);
            const QString error = summary.value("error").toString();
            if (cancel) {
                check(error.isEmpty() && summary.value("cancelled").toBool(), c38 + ": a cancel: " + error.toStdString());
            } else {
                check(error == QStringLiteral("the look at the stick failed on purpose"),
                      c38 + ": a plain failure with the change's message: " + error.toStdString());
            }
            const auto after = files();
            std::string differs;
            for (const auto &[name, bytes] : after) {
                differs += before.contains(name) ? (before.at(name) == bytes ? "" : " changed " + name) : " new " + name;
            }
            for (const auto &[name, bytes] : before) {
                differs += after.contains(name) ? "" : " gone " + name;
            }
            check(differs.empty(), c38 + ": the stick as it was, byte for byte:" + differs);
            check(!session->interruptedSave(), c38 + ": no interrupted save");
            check(session->pendingCount() == 2, c38 + ": both changes still staged (" + std::to_string(session->pendingCount()) + ")");
            check(session->canUndo(), c38 + ": Undo Last Save still offered");
            session->discard();
        }
        const QString undone = undo(session).value("error").toString();
        check(undone.isEmpty() && stick.asBefore(), "case 38: Undo Last Save takes back the first save: " + undone.toStdString());
        std::cout << "case 38 (a look before the save that throws: failed or cancelled, nothing written) done\n";
    }

    // ---- 39. all in, but the stick did not take the last flush (#542) ------------------------------------
    if (runs(2, "39")) {
        pulled = false;
        // The flush of the whole stick fails while `when` holds, once.
        const auto loseWhen = [](const Stick &stick, std::function<bool()> when) {
            infrastructure::setFilesystemFlushForTests(
                [root = pathToUtf8(stick.root), when = std::move(when), lost = false](const std::string &path,
                                                                                      std::error_code &error) mutable {
                    if (lost || path != root || !when()) {
                        return infrastructure::FilesystemFlush::Done;
                    }
                    lost = true;
                    error = std::make_error_code(std::errc::io_error);
                    return infrastructure::FilesystemFlush::Failed;
                });
        };
        const auto said = [](const QVariantMap &summary, const char *key) { return summary.value(QLatin1String(key)).toString(); };
        const QString NotTaken = QString::fromUtf8(StickDidNotTakeIt::NotTaken);
        const auto offered = [](LibraryEditSession *session) {
            return session->canUndo() && session->interruptedSave()
                && fs::exists(infrastructure::backup::interruptedSaveNote(session->stickBackupDir()));
        };
        const auto saveLine = [&](LibraryEditSession *session, std::unique_ptr<PendingChange> change) {
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            check(session->stage(std::move(change)), "case 39: staged");
            session->save();
            const QVariantMap summary = finishOne(finished);
            infrastructure::setFilesystemFlushForTests({});
            return summary;
        };
        // A save: its undo and its note stay, and a file the stick then lost
        // is no other program's work.
        {
            Stick stick(scratch / "thirty-nine-a");
            LibraryEditSession *session = open(QStringLiteral("lib-39a"), stick);
            loseWhen(stick, [&] { return stick.lines() == std::vector<int>{1, 1, 1}; });
            const QVariantMap saved = saveLine(session, std::make_unique<LineChange>(stick.files(), false));
            check(said(saved, "error").isEmpty() && said(saved, "warning").contains(NotTaken)
                      && said(saved, "warning").contains(QStringLiteral(
                          "then press Undo Last Save if something is missing or damaged, before you save again.")),
                  "case 39a: said, and what to do: " + said(saved, "error").toStdString() + said(saved, "warning").toStdString());
            check(offered(session) && session->pendingCount() == 0, "case 39a: the undo and its note stay");
            write(stick.standIns[1], "");  // what the replug shows
            QString asked;
            const QVariantMap undone = undoAnsweringYes(session, &asked);
            check(!asked.isEmpty() && !asked.contains(QStringLiteral("by a player")), "case 39a: it asks: " + asked.toStdString());
            check(said(undone, "error").isEmpty() && stick.asBefore(),
                  "case 39a: undone: " + said(undone, "error").toStdString());
            check(!session->canUndo() && !session->interruptedSave()
                      && !fs::exists(infrastructure::backup::interruptedSaveNote(session->stickBackupDir())),
                  "case 39a: and nothing is offered after it");
        }
        // The same with its note lost too: about the undo (#600), not about
        // Carry On (#602), and green without that. Undone when every file is
        // as the save left it, asked about otherwise.
        for (const bool lostAFile : {false, true}) {
            const std::string c = lostAFile ? "case 39a, no note, a file lost" : "case 39a, no note";
            Stick stick(scratch / (lostAFile ? "thirty-nine-a3" : "thirty-nine-a2"));
            LibraryEditSession *session = open(lostAFile ? QStringLiteral("lib-39a3") : QStringLiteral("lib-39a2"), stick);
            loseWhen(stick, [&] { return stick.lines() == std::vector<int>{1, 1, 1}; });
            const QVariantMap saved = saveLine(session, std::make_unique<LineChange>(stick.files(), false));
            check(said(saved, "error").isEmpty() && offered(session), c + ": saved, and the undo offered");
            loseNote(session, "gone");
            if (lostAFile) {
                write(stick.standIns[1], "");
            }
            QString asked;
            const QVariantMap undone = undoAnsweringYes(session, &asked);
            check(lostAFile ? asked.contains(QStringLiteral("no longer on the stick")) : asked.isEmpty(),
                  c + ": asked: " + asked.toStdString());
            check(said(undone, "error").isEmpty() && stick.asBefore() && !session->canUndo(),
                  c + ": undone: " + said(undone, "error").toStdString());
        }
        // The undo itself: offered again.
        {
            Stick stick(scratch / "thirty-nine-b");
            LibraryEditSession *session = open(QStringLiteral("lib-39b"), stick);
            saveLine(session, std::make_unique<LineChange>(stick.files(), false));
            check(!session->interruptedSave(), "case 39b: a save that is in");
            loseWhen(stick, [&] { return stick.asBefore(); });
            const QVariantMap undone = undo(session);
            infrastructure::setFilesystemFlushForTests({});
            check(said(undone, "error").isEmpty() && said(undone, "warning").contains(NotTaken)
                      && said(undone, "warning").contains(QStringLiteral("press Undo Last Save again")),
                  "case 39b: said: " + said(undone, "error").toStdString() + said(undone, "warning").toStdString());
            check(offered(session), "case 39b: the undo and its note stay");
            write(stick.standIns[2], std::string(Before) + Line);  // the stick has the old content still
            const QVariantMap again = undoAnsweringYes(session);
            check(said(again, "error").isEmpty() && stick.asBefore() && !session->canUndo(),
                  "case 39b: undone the second time: " + said(again, "error").toStdString());
        }
        // Carry On's put-back: nothing is saved on top of it.
        {
            Stick stick(scratch / "thirty-nine-c");
            LibraryEditSession *session = open(QStringLiteral("lib-39c"), stick);
            check(pullMidSave(session, stick), "case 39c: the pull leaves an interrupted save");
            pulled = false;
            session->setStickPresent(true, QStringLiteral("hardware"));
            loseWhen(stick, [&] { return stick.asBefore(); });
            const QString error = said(carryOn(session), "error");
            infrastructure::setFilesystemFlushForTests({});
            check(error.contains(QStringLiteral("could not first put back")) && error.contains(NotTaken),
                  "case 39c: said: " + error.toStdString());
            check(stick.asBefore() && session->pendingCount() == 1 && offered(session),
                  "case 39c: nothing saved on top (lines " + ::said(stick.lines()) + ")");
            const QString again = said(carryOn(session), "error");
            check(again.isEmpty() && stick.lines() == std::vector<int>{1, 1, 1},
                  "case 39c: carried on the second time: " + again.toStdString());
        }
        // The first half of a click: the second does not follow.
        {
            const std::string TreeLine = "the tree edit\n";
            Stick stick(scratch / "thirty-nine-d");
            LibraryEditSession *session = open(QStringLiteral("lib-39d"), stick);
            check(session->stage(std::make_unique<LineChange>(stick.files(), false, TreeLine, QStringLiteral("test:tree"), true)),
                  "case 39d: the tree edit stages");
            loseWhen(stick, [&] { return stick.lines() == std::vector<int>{1, 1, 1}; });
            const QVariantMap saved = saveLine(session, std::make_unique<LineChange>(stick.files(), false, Line, QStringLiteral("test:first")));
            check(stick.lines(TreeLine) == std::vector<int>{0, 0, 0} && session->pendingCount() == 1 && offered(session),
                  "case 39d: the second half waits (lines " + ::said(stick.lines(TreeLine)) + ")");
            // As the button is called while something is staged.
            check(said(saved, "warning").contains(QStringLiteral("then press Discard and Undo Last Save if something is missing or "
                                                                 "damaged, before you save again")),
                  "case 39d: said with an edit waiting: " + said(saved, "warning").toStdString());
            session->discard();
            check(said(undoAnsweringYes(session), "error").isEmpty() && stick.asBefore(), "case 39d: and the first is undone");
        }
        // Cancelled before its first change, and the flush lost: the backup
        // stays, and its note.
        {
            class CancelsFirst : public LineChange
            {
            public:
                CancelsFirst(std::vector<std::string> files, LibraryEditSession *session, std::atomic<bool> &cancelled)
                    : LineChange(std::move(files), false), m_session(session), m_cancelled(cancelled)
                {
                }
                // With the backup made, and nothing changed yet.
                void beforeSave(SaveContext &) override
                {
                    if (QThread::currentThread() != m_session->thread()) {
                        QMetaObject::invokeMethod(m_session, [s = m_session] { s->cancelWrite(); }, Qt::BlockingQueuedConnection);
                        m_cancelled = true;
                    }
                }

            private:
                LibraryEditSession *m_session;
                std::atomic<bool> &m_cancelled;
            };
            for (const bool lost : {false, true}) {
                const std::string name = lost ? "case 39e: " : "case 39e, all taken: ";
                Stick stick(scratch / (lost ? "thirty-nine-e" : "thirty-nine-e-taken"));
                LibraryEditSession *session = open(lost ? QStringLiteral("lib-39e") : QStringLiteral("lib-39e-taken"), stick);
                std::atomic<bool> cancelled{false};
                loseWhen(stick, [&cancelled, lost] { return lost && cancelled; });
                const QVariantMap summary = saveLine(session, std::make_unique<CancelsFirst>(stick.files(), session, cancelled));
                check(summary.value("cancelled").toBool() && stick.asBefore(), name + "cancelled, nothing written");
                const auto records = infrastructure::backup::FilesystemBackupStore(session->stickBackupDir()).list().size();
                check(records == (lost ? 1u : 0u) && session->canUndo() == lost && offered(session) == lost,
                      name + "backups: " + std::to_string(records) + " " + said(summary, "warning").toStdString()
                          + said(summary, "error").toStdString());
            }
        }
        // The save flushes twice, before its records may go and as its very
        // last step (#523): whichever is lost, it is said once.
        const auto loseFlushes = [](const Stick &stick, std::function<bool()> from, std::set<int> which, int &made) {
            infrastructure::setFilesystemFlushForTests([root = pathToUtf8(stick.root), from = std::move(from),
                                                        which = std::move(which), &made](const std::string &path,
                                                                                         std::error_code &error) {
                if (path != root || !from() || !which.contains(++made)) {
                    return infrastructure::FilesystemFlush::Done;
                }
                error = std::make_error_code(std::errc::io_error);
                return infrastructure::FilesystemFlush::Failed;
            });
        };
        int round = 0;
        for (const std::set<int> &which : {std::set<int>{1}, std::set<int>{2}, std::set<int>{1, 2}}) {
            const std::string number = std::to_string(++round);
            const std::string name = "case 39g, round " + number + ": ";
            {
                Stick stick(scratch / ("thirty-nine-g-in-" + number));
                LibraryEditSession *session = open(QStringLiteral("lib-39g-in-") + QString::number(round), stick);
                int made = 0;
                loseFlushes(stick, [&] { return stick.lines() == std::vector<int>{1, 1, 1}; }, which, made);
                const QVariantMap saved = saveLine(session, std::make_unique<LineChange>(stick.files(), false));
                check(made == 2, name + "two flushes: " + std::to_string(made));
                check(said(saved, "error").isEmpty() && said(saved, "warning").count(NotTaken) == 1
                          && said(saved, "warning").contains(QStringLiteral("press Undo Last Save if")),
                      name + "said once: " + said(saved, "error").toStdString() + said(saved, "warning").toStdString());
                check(offered(session), name + "the undo and its note stay");
                check(said(undoAnsweringYes(session), "error").isEmpty() && stick.asBefore(), name + "and it is undone");
            }
            {
                // Failed and gone back: its records go only when the stick
                // took what was put back.
                Stick stick(scratch / ("thirty-nine-g-back-" + number));
                LibraryEditSession *session = open(QStringLiteral("lib-39g-back-") + QString::number(round), stick);
                std::atomic<bool> wrote{false};
                class Fails : public RewriteAndFailChange
                {
                public:
                    Fails(fs::path file, std::atomic<bool> &wrote) : RewriteAndFailChange(std::move(file)), m_wrote(wrote) {}
                    ChangeOutcome apply(SaveContext &ctx) override
                    {
                        m_wrote = true;
                        return RewriteAndFailChange::apply(ctx);
                    }

                private:
                    std::atomic<bool> &m_wrote;
                };
                int made = 0;
                loseFlushes(stick, [&] { return wrote && stick.asBefore(); }, which, made);
                const QString error = said(saveLine(session, std::make_unique<Fails>(stick.standIns[1], wrote)), "error");
                const bool kept = which.contains(1);
                check(made == 2 && stick.asBefore(), name + "went back, flushes: " + std::to_string(made));
                check(error.contains(QStringLiteral("on purpose")) && error.count(NotTaken) == 1
                          && error.contains(kept ? QStringLiteral("press Discard and Undo Last Save")
                                                 : QStringLiteral("then save again")),
                      name + "said once: " + error.toStdString());
                check(offered(session) == kept && session->canUndo() == kept, name + "its backup stays only for the first");
            }
        }
        // Thrown out of the save: its one flush is told in the error.
        {
            class ThrowsAfter : public LineChange
            {
            public:
                explicit ThrowsAfter(std::vector<std::string> files) : LineChange(std::move(files), false) {}
                ChangeOutcome apply(SaveContext &ctx) override
                {
                    ChangeOutcome outcome = LineChange::apply(ctx);
                    m_applied = true;
                    return outcome;
                }
                QStringList unitKeys() const override
                {
                    if (m_applied.exchange(false)) {
                        throw std::runtime_error("thrown by the test");
                    }
                    return {};
                }

            private:
                mutable std::atomic<bool> m_applied{false};
            };
            Stick stick(scratch / "thirty-nine-h");
            LibraryEditSession *session = open(QStringLiteral("lib-39h"), stick);
            loseWhen(stick, [&] { return stick.lines() == std::vector<int>{1, 1, 1}; });
            const QString error = said(saveLine(session, std::make_unique<ThrowsAfter>(stick.files())), "error");
            check(error.contains(QStringLiteral("thrown by the test")) && error.count(NotTaken) == 1
                      && error.contains(QStringLiteral("press Discard and Undo Last Save")),
                  "case 39h: said in the error: " + error.toStdString());
            check(offered(session), "case 39h: the undo and its note stay");
        }
        // No backup, so nothing to go back to: none is offered or named.
        {
            static bool backedUp = false;
            class NoWayBack : public LineChange
            {
            public:
                explicit NoWayBack(std::vector<std::string> files) : LineChange(files, false), m_first(files.front()) {}
                bool savesWithoutUndoCopy() const override { return true; }
                ChangeOutcome apply(SaveContext &ctx) override
                {
                    ctx.aboutToRemoveForGood();
                    // Room again: a backup made now, as the import record's
                    // at the end of a save, is no undo of what was removed.
                    infrastructure::backup::spaceMeterForTesting() = nullptr;
                    ctx.backupOnce(m_first, "after the removal");
                    backedUp = ctx.hasBackups();
                    return LineChange::apply(ctx);
                }

            private:
                std::string m_first;
            };
            class NamesNoFile : public LineChange
            {
            public:
                explicit NamesNoFile(std::vector<std::string> files) : LineChange(std::move(files), false) {}
                std::vector<BackupTarget> filesToBackup(SaveContext &) const override { return {}; }
            };
            for (const bool removes : {true, false}) {
                const std::string name = removes ? "case 39f, removed for good: " : "case 39f, nothing backed up: ";
                Stick stick(scratch / (removes ? "thirty-nine-f" : "thirty-nine-f-none"));
                if (removes) {  // no room for a backup on the stick
                    infrastructure::backup::spaceMeterForTesting() = [root = pathToUtf8(stick.root)](const fs::path &where,
                                                                                                    std::error_code &) {
                        infrastructure::backup::SpaceFigures figures;
                        figures.filesystemBytes = pathToUtf8(where).rfind(root, 0) == 0 ? 0 : std::uint64_t{60} << 30;
                        return std::optional<infrastructure::backup::SpaceFigures>(figures);
                    };
                }
                LibraryEditSession *session = open(removes ? QStringLiteral("lib-39f") : QStringLiteral("lib-39f-none"), stick);
                loseWhen(stick, [&] { return stick.lines() == std::vector<int>{1, 1, 1}; });
                const std::string backups = infrastructure::backup::backupDirForStickRoot(pathToUtf8(stick.root));
                std::unique_ptr<PendingChange> change;
                if (removes) {
                    change = std::make_unique<NoWayBack>(stick.files());
                } else {
                    change = std::make_unique<NamesNoFile>(stick.files());
                    // An earlier save's: the save that is in takes it off.
                    fs::create_directories(pathFromUtf8(backups));
                    check(infrastructure::backup::noteSaveInProgress(backups, {"earlier"}), name + "noted");
                }
                const QVariantMap saved = saveLine(session, std::move(change));
                infrastructure::backup::spaceMeterForTesting() = nullptr;
                check(said(saved, "error").isEmpty() && said(saved, "warning").contains(NotTaken)
                          && said(saved, "warning").contains(QStringLiteral("check that nothing is missing"))
                          && !said(saved, "warning").contains(QStringLiteral("Undo Last Save")),
                      name + said(saved, "error").toStdString() + said(saved, "warning").toStdString());
                check(!session->interruptedSave() && !session->canUndo(), name + "no undo is offered");
                check(!removes || backedUp, name + "it made a backup after the removal");
                check(infrastructure::backup::interruptedSaveRecords(backups).empty(),
                      name + "nor after a restart, by the note on the stick");
            }
            // As the first half of a click: the second does not follow.
            const std::string TreeLine = "the tree edit\n";
            Stick stick(scratch / "thirty-nine-f-half");
            LibraryEditSession *session = open(QStringLiteral("lib-39f-half"), stick);
            check(session->stage(std::make_unique<LineChange>(stick.files(), false, TreeLine, QStringLiteral("test:tree"), true)),
                  "case 39f, a half: the tree edit stages");
            loseWhen(stick, [&] { return stick.lines() == std::vector<int>{1, 1, 1}; });
            const QVariantMap saved = saveLine(session, std::make_unique<NamesNoFile>(stick.files()));
            check(said(saved, "error").isEmpty() && said(saved, "warning").contains(NotTaken),
                  "case 39f, a half: " + said(saved, "error").toStdString() + said(saved, "warning").toStdString());
            check(stick.lines(TreeLine) == std::vector<int>{0, 0, 0} && session->pendingCount() == 1,
                  "case 39f, a half: the second half waits (lines " + ::said(stick.lines(TreeLine)) + ")");
            session->discard();
        }
        // Short of room, an undo gone through releases old records before the
        // last flush. Where one it restored from went, it cannot be pressed
        // again; where only an older one did, it can.
        {
            class TwoRecords : public LineChange
            {
            public:
                TwoRecords(std::vector<std::string> files, bool pullAfterFirst) : LineChange(std::move(files), pullAfterFirst) {}
                std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override
                {
                    std::vector<BackupTarget> targets = LineChange::filesToBackup(ctx);
                    targets.front().label = "carry-on-test-first";
                    return targets;
                }
            };
            std::atomic<int> released{0};
            const auto tight = [&](bool on) {
                infrastructure::backup::StickSpace space;
                space.capacityBytes = std::uint64_t{64} << 30;
                space.freeBytes = on ? 1 : std::uint64_t{60} << 30;
                SaveContext::setDefaultMeasuredSpaceForTesting(space);
                released = 0;
                infrastructure::backup::FilesystemBackupStore::setAfterReleaseForTesting([&](const std::string &) { ++released; });
            };
            const auto roomAgain = [] {
                infrastructure::setFilesystemFlushForTests({});
                infrastructure::backup::FilesystemBackupStore::setAfterReleaseForTesting({});
                SaveContext::setDefaultMeasuredSpaceForTesting(std::nullopt);
            };
            const QString look = QStringLiteral("then check that nothing is missing");
            for (const bool ownGoes : {true, false}) {
                const std::string name = ownGoes ? "case 39i, its record gone: " : "case 39i, an older record gone: ";
                Stick stick(scratch / (ownGoes ? "thirty-nine-i-own" : "thirty-nine-i-older"));
                LibraryEditSession *session = open(ownGoes ? QStringLiteral("lib-39i-own") : QStringLiteral("lib-39i-older"), stick);
                tight(false);
                if (ownGoes) {
                    saveLine(session, std::make_unique<TwoRecords>(stick.files(), false));
                } else {
                    saveLine(session, std::make_unique<LineChange>(stick.files(), false, "an earlier save\n", QStringLiteral("test:earlier")));
                    saveLine(session, std::make_unique<LineChange>(stick.files(), false));
                }
                tight(true);
                loseWhen(stick, [&] { return released > 0; });
                const QVariantMap undone = undo(session);
                roomAgain();
                const QString warning = said(undone, "warning");
                check(released == 1 && stick.lines() == std::vector<int>{0, 0, 0},
                      name + "undone, released " + std::to_string(released) + ": " + said(undone, "error").toStdString());
                check(said(undone, "error").isEmpty() && warning.count(NotTaken) == 1 && warning.contains(look) == ownGoes
                          && warning.contains(QStringLiteral("press Undo Last Save again")) == !ownGoes,
                      name + "said: " + said(undone, "error").toStdString() + warning.toStdString());
                check(session->canUndo() == !ownGoes && session->interruptedSave() == !ownGoes, name + "offered again or not");
                if (!ownGoes) {
                    write(stick.standIns[2], read(stick.standIns[2]) + Line);  // the stick has the old content still
                    const QVariantMap again = undoAnsweringYes(session);
                    check(said(again, "error").isEmpty() && stick.lines() == std::vector<int>{0, 0, 0} && !session->canUndo(),
                          name + "undone the second time: " + said(again, "error").toStdString());
                }
            }
            // Carry On's put-back, the same: not to be done again, and
            // nothing is saved on top of it unasked.
            Stick stick(scratch / "thirty-nine-i-carry-on");
            LibraryEditSession *session = open(QStringLiteral("lib-39i-carry-on"), stick);
            tight(false);
            pulled = false;
            check(!said(saveLine(session, std::make_unique<TwoRecords>(stick.files(), true)), "error").isEmpty()
                      && session->saveFinishesInterruptedFirst(),
                  "case 39i, Carry On: the pull leaves an interrupted save");
            session->setStickPresent(false, QStringLiteral("hardware"));
            pulled = false;
            session->setStickPresent(true, QStringLiteral("hardware"));
            tight(true);
            loseWhen(stick, [&] { return released > 0; });
            const QString error = said(carryOn(session), "error");
            roomAgain();
            check(released == 1 && stick.asBefore() && session->pendingCount() == 1,
                  "case 39i, Carry On: put back, nothing saved on top (lines " + ::said(stick.lines()) + "), released "
                      + std::to_string(released));
            check(error.count(NotTaken) == 1 && error.contains(look) && error.contains(QStringLiteral("before you save again"))
                      && !error.contains(QStringLiteral("press Carry On")),
                  "case 39i, Carry On: said: " + error.toStdString());
            check(!session->interruptedSave() && !session->canUndo() && !session->saveFinishesInterruptedFirst(),
                  "case 39i, Carry On: no undo is offered that lacks a record");
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            session->save();
            const QString saved = said(finishOne(finished), "error");
            check(saved.isEmpty() && stick.lines() == std::vector<int>{1, 1, 1} && session->pendingCount() == 0,
                  "case 39i, Carry On: saved after the look: " + saved.toStdString());
        }
        std::cout << "case 39 (the stick did not take the last flush: the undo stays) done\n";
    }

    // ---- 40. pulled once all is written, before the save's last step (#619) ------------------------------
    // Every file then reads as absent, also for what the undo is to compare
    // with. That proves nothing: the undo goes by the files.
    if (runs(2, "40")) {
        pulled = false;
        const auto said = [](const QVariantMap &summary, const char *key) { return summary.value(QLatin1String(key)).toString(); };
        const auto warned = [&said](const QVariantMap &summary) {
            return said(summary, "error").toStdString() + said(summary, "warning").toStdString();
        };
        // Pulled in flush `which` of the whole stick from `from` on: the
        // first is before the save notes what it left, the second its very last
        // step.
        const auto pullAtFlush = [](const Stick &stick, int which, std::function<bool()> from) {
            infrastructure::setFilesystemFlushForTests([folder = stick.root, root = pathToUtf8(stick.root), which,
                                                        from = std::move(from), made = 0](const std::string &path,
                                                                                          std::error_code &error) mutable {
                if (path != root || made >= which || !from() || ++made < which) {
                    return infrastructure::FilesystemFlush::Done;
                }
                pull(folder);
                error = std::make_error_code(std::errc::no_such_file_or_directory);
                return infrastructure::FilesystemFlush::Failed;
            });
        };
        const auto replug = [](LibraryEditSession *session, const Stick &stick) {
            infrastructure::setFilesystemFlushForTests({});
            session->setStickPresent(false, QStringLiteral("hardware"));
            putBack(stick.root);
            session->setStickPresent(true, QStringLiteral("hardware"));
        };
        const auto offered = [](LibraryEditSession *session) {
            return session->canUndo() && session->interruptedSave()
                && fs::exists(infrastructure::backup::interruptedSaveNote(session->stickBackupDir()));
        };
        const auto saveIt = [](LibraryEditSession *session, std::unique_ptr<PendingChange> change) {
            QSignalSpy finished(session, &LibraryEditSession::saveFinished);
            check(session->stage(std::move(change)), "case 40: staged");
            session->save();
            return finishOne(finished);
        };
        const QString Removed = QStringLiteral("This USB Stick was removed before this save was finished");
        const QString RemovedPuttingBack = QStringLiteral("This USB Stick was removed before everything was put back");

        for (const int flush : {1, 2}) {
            for (const std::string found : {"as left", "written by a player", "a database"}) {
                const std::string c = "case 40a (" + found + ", flush " + std::to_string(flush) + ")";
                const std::string name = "forty-a-" + std::to_string(flush) + found.substr(0, 1) + std::to_string(found.size());
                Stick stick(scratch / name, Pullable::Yes);
                const fs::path db = stick.engine / "Database2" / "m.db";
                const bool database = found == "a database";
                if (database) {
                    check(runSql(db, "PRAGMA journal_mode=DELETE; CREATE TABLE t (x TEXT); INSERT INTO t VALUES ('before')"),
                          c + ": a database made");
                }
                const std::string dbBefore = read(db);
                LibraryEditSession *session = open(QString::fromStdString("lib-" + name), stick);
                pullAtFlush(stick, flush, [&stick] { return stick.lines() == std::vector<int>{1, 1, 1}; });
                const QVariantMap saved = database
                    ? saveIt(session, std::make_unique<HalfChange>(QStringLiteral("test:40"), false, db, stick.files(), false, false))
                    : saveIt(session, std::make_unique<LineChange>(stick.files(), false));
                replug(session, stick);
                check(said(saved, "error").isEmpty() && said(saved, "warning").count(Removed) == 1
                          && said(saved, "warning").contains(QStringLiteral("Plug it in again, then press Undo Last Save if "
                                                                            "something is missing or damaged")),
                      c + ": said once, and what to do: " + warned(saved));
                check(offered(session) && session->pendingCount() == 0 && stick.lines() == std::vector<int>{1, 1, 1},
                      c + ": it is in, and its undo and note stay");
                const std::string theirs = "a play written by a player\n";
                if (found == "written by a player") {
                    write(stick.standIns[1], read(stick.standIns[1]) + theirs);
                }
                const QVariantMap first = undo(session);
                const QString asked = said(first, "undoQuestion");
                if (found == "as left") {
                    check(asked.isEmpty(), c + ": every file is proven, so it does not ask: " + asked.toStdString());
                } else {
                    check(asked.startsWith(CannotTell + QStringLiteral("this was changed: the %1 library.\n")
                                                               .arg(database ? QStringLiteral("Engine") : QStringLiteral("rekordbox")))
                              && asked.endsWith(PutBack)
                              && !asked.contains(QStringLiteral("since that save")) && !asked.contains(QStringLiteral("by a player")),
                          c + ": it asks, and says why: " + asked.toStdString() + said(first, "error").toStdString());
                    check(stick.lines() == std::vector<int>{1, 1, 1} && session->canUndo(), c + ": nothing is written before the yes");
                    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
                    session->undoLastSaveOverAsked();
                    const QString error = said(finishPressed(session, finished), "error");
                    check(error.isEmpty(), c + ": undone after the yes: " + error.toStdString());
                }
                check(said(first, "error").isEmpty() || !asked.isEmpty(), c + ": undone: " + said(first, "error").toStdString());
                check(stick.asBefore() && read(db) == dbBefore, c + ": all is as before (lines " + ::said(stick.lines()) + ")");
                check(!session->canUndo() && !session->interruptedSave()
                          && !fs::exists(infrastructure::backup::interruptedSaveNote(session->stickBackupDir())),
                      c + ": and nothing is offered after it");
            }

            // The undo itself: offered again, and goes through.
            {
                const std::string c = "case 40b (flush " + std::to_string(flush) + ")";
                Stick stick(scratch / ("forty-b-" + std::to_string(flush)), Pullable::Yes);
                LibraryEditSession *session = open(QStringLiteral("lib-40b-%1").arg(flush), stick);
                const QVariantMap saved = saveIt(session, std::make_unique<LineChange>(stick.files(), false));
                check(warned(saved).empty() && !session->interruptedSave(), c + ": a save that is in: " + warned(saved));
                pullAtFlush(stick, flush, [&stick] { return stick.asBefore(); });
                const QVariantMap undone = undo(session);
                replug(session, stick);
                check(said(undone, "error").isEmpty() && said(undone, "warning").count(RemovedPuttingBack) == 1
                          && said(undone, "warning").contains(QStringLiteral("press Undo Last Save again")),
                      c + ": said: " + warned(undone));
                check(offered(session), c + ": the undo and its note stay");
                const QVariantMap again = undoAnsweringYes(session);
                check(said(again, "error").isEmpty() && stick.asBefore() && !session->canUndo(),
                      c + ": undone the second time: " + said(again, "error").toStdString());
            }

            // Carry On's put-back: nothing is saved on top of it.
            {
                const std::string c = "case 40c (flush " + std::to_string(flush) + ")";
                Stick stick(scratch / ("forty-c-" + std::to_string(flush)), Pullable::Yes);
                LibraryEditSession *session = open(QStringLiteral("lib-40c-%1").arg(flush), stick);
                check(pullMidSave(session, stick), c + ": the pull leaves an interrupted save");
                pulled = false;
                session->setStickPresent(true, QStringLiteral("hardware"));
                pullAtFlush(stick, flush, [&stick] { return stick.asBefore(); });
                const QString error = said(carryOn(session), "error");
                replug(session, stick);
                check(error.contains(QStringLiteral("could not first put back")) && error.contains(RemovedPuttingBack)
                          && error.contains(QStringLiteral("press Carry On again")),
                      c + ": said: " + error.toStdString());
                check(stick.asBefore() && session->pendingCount() == 1 && offered(session),
                      c + ": nothing saved on top (lines " + ::said(stick.lines()) + ")");
                const QString again = said(carryOn(session), "error");
                check(again.isEmpty() && stick.lines() == std::vector<int>{1, 1, 1},
                      c + ": carried on the second time: " + again.toStdString());
            }
        }

        // Back before the save looks: its folder is there each time, and only
        // the device monitor saw it go.
        for (const int flush : {1, 2}) {
            const std::string c = "case 40e (gone and back, flush " + std::to_string(flush) + ")";
            Stick stick(scratch / ("forty-e-" + std::to_string(flush)));
            LibraryEditSession *session = open(QStringLiteral("lib-40e-%1").arg(flush), stick);
            int made = 0;
            infrastructure::setFilesystemFlushForTests([&, root = pathToUtf8(stick.root)](const std::string &path, std::error_code &) {
                if (path == root && stick.lines() == std::vector<int>{1, 1, 1} && ++made == flush) {
                    const QString place = pathToQString(stick.root);
                    StickEvents::instance().announceStickGone(place);
                    StickEvents::instance().announceStickBack(place, QStringLiteral("hardware"), QStringLiteral("uuid-S5"));
                }
                return infrastructure::FilesystemFlush::Done;
            });
            const QVariantMap saved = saveIt(session, std::make_unique<LineChange>(stick.files(), false));
            infrastructure::setFilesystemFlushForTests({});
            check(made >= flush, c + ": it went in that flush: " + std::to_string(made));
            check(said(saved, "error").isEmpty() && said(saved, "warning").count(Removed) == 1, c + ": said once: " + warned(saved));
            check(offered(session) && stick.lines() == std::vector<int>{1, 1, 1}, c + ": it is in, and its undo and note stay");
            const QVariantMap undone = undo(session);
            check(said(undone, "undoQuestion").isEmpty() && said(undone, "error").isEmpty() && stick.asBefore() && !session->canUndo(),
                  c + ": undone, every file proven: " + said(undone, "error").toStdString());
        }

        // What counts as the stick gone: its folder, or all that was in it. Not
        // its library folders, which the undo of the save that made them takes
        // away.
        {
            Stick stick(scratch / "forty-d", Pullable::Yes);
            write(stick.root / "Seabass" / "kept", "a backup");
            const auto context = [&stick] {
                return std::make_unique<SaveContext>(application::CancellationToken(), application::NullProgressReporter::instance(),
                                                     nullptr, pathToQString(stick.pioneer), pathToQString(stick.engine));
            };
            auto ctx = context();
            check(!ctx->stickWentBeforeTheEnd(), "case 40d: the stick is there");
            fs::remove_all(stick.pioneer);
            fs::remove_all(stick.engine);
            check(!ctx->stickWentBeforeTheEnd(), "case 40d: without its libraries it is still there");
            pull(stick.root);
            check(ctx->stickWentBeforeTheEnd(), "case 40d: pulled");
            putBack(stick.root);
            check(ctx->stickWentBeforeTheEnd(), "case 40d: back, it did go");
            ctx = context();
            fs::remove_all(stick.root / "Seabass");
            check(ctx->stickWentBeforeTheEnd(), "case 40d: an empty mount point left behind");
            ctx = context();
            write(stick.root / "Seabass" / "kept", "a backup");
            check(!ctx->stickWentBeforeTheEnd(), "case 40d: there again");
            ctx->setStickWasPulled([] { return true; });
            check(ctx->stickWentBeforeTheEnd(), "case 40d: seen to go by the device monitor");
        }
        std::cout << "case 40 (pulled before the save's last step: said, and the undo goes by the files) done\n";
    }

    infrastructure::setDurableStepFailureForTests(nullptr);
    check(notRun.isEmpty(), "SEABASS_CARRY_ON_CASES names what is no case here, or not in this part: "
                                + notRun.join(QLatin1Char(' ')).toStdString());
    if (failures > 0) {
        std::cerr << "carry_on_interrupted_save_test: " << failures << " FAILED\n";
        return 1;
    }
    std::cout << "carry_on_interrupted_save_test: all passed\n";
    return 0;
}
