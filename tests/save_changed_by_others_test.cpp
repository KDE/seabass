// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A save that succeeds although another program wrote a library while it
// waited (#514). Seabass has written Engine's m.db, with its own connection
// still open, and waits for export.pdb, which another program holds. In that
// wait the other program writes m.db. The save ends normally; it has to say
// so, leave no log of its own beside their database, keep their write, and
// leave nothing that vouches for m.db as Seabass's, so Undo Last Save asks
// before it replaces it.
//
// First, what closing a connection of Seabass's does to a database another
// program wrote meanwhile, in WAL and in rollback mode, in either order with
// moving the log aside: the reason the end of the save closes the way it
// does.
//
// Elsewhere than on Windows the other program's hold comes from
// fileIsOpenForTesting() and fileIsUnreadableForTesting().

#include <QString>
#include <QStringList>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <djinterop/djinterop.hpp>
#include <sqlite3.h>

#include "application/path_key.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "gui/edit/changes/restore_backups_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/sqlite_hold_shared.hpp"
#include "infrastructure/undo_fingerprint.hpp"
#include "infrastructure/unreadable_for_testing.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::gui;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok    " : "FAIL  ") << what << "\n";
    failures += ok ? 0 : 1;
}

std::string read(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

// In place, as a program writes a file it has open.
void writeInPlace(const fs::path &file, const std::string &bytes)
{
    std::fstream out(file, std::ios::binary | std::ios::in | std::ios::out);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    out.close();
    fs::resize_file(file, bytes.size());
}

sqlite3 *open(const fs::path &db, int flags = SQLITE_OPEN_READWRITE)
{
    sqlite3 *handle = nullptr;
    sqlite3_open_v2(pathToUtf8(db).c_str(), &handle, flags, nullptr);
    return handle;
}

std::string ask(sqlite3 *handle, const std::string &sql)
{
    std::string answer;
    sqlite3_stmt *statement = nullptr;
    if (sqlite3_prepare_v2(handle, sql.c_str(), -1, &statement, nullptr) == SQLITE_OK) {
        if (sqlite3_step(statement) == SQLITE_ROW && sqlite3_column_text(statement, 0)) {
            answer = reinterpret_cast<const char *>(sqlite3_column_text(statement, 0));
        }
    } else {
        answer = std::string("error: ") + sqlite3_errmsg(handle);
    }
    sqlite3_finalize(statement);
    return answer;
}

std::string ask(const fs::path &db, const std::string &sql)
{
    sqlite3 *handle = open(db);
    const std::string answer = ask(handle, sql);
    sqlite3_close(handle);
    return answer;
}

// What a program that opens `db` now finds: copied first with what lies
// beside it, so nothing here plays a log into the stick's own file.
std::string seenByTheNextProgram(const fs::path &db, const std::string &sql)
{
    const fs::path copy = db.parent_path().parent_path() / "seen";
    fs::remove_all(copy);
    fs::create_directories(copy);
    for (const char *suffix : {"", "-wal", "-journal"}) {
        const fs::path from = pathFromUtf8(pathToUtf8(db) + suffix);
        if (fs::exists(from)) {
            fs::copy_file(from, pathFromUtf8(pathToUtf8(copy / "m.db") + suffix));
        }
    }
    sqlite3 *handle = open(copy / "m.db");
    const std::string integrity = ask(handle, "PRAGMA integrity_check;");
    const std::string answer = ask(handle, sql);
    sqlite3_close(handle);
    fs::remove_all(copy);
    return integrity == "ok" ? answer : "damaged: " + integrity;
}

constexpr const char *Title = "SELECT title FROM Track WHERE id = 1;";

// A new Engine library in `mode`, with one track called "before".
fs::path newEngineLibrary(const fs::path &engine, const std::string &mode)
{
    fs::create_directories(engine);
    {
        auto db = djinterop::engine::create_database(pathToUtf8(engine));
        djinterop::track_snapshot s;
        s.title = "before";
        s.relative_path = "../Contents/track.flac";
        s.sample_rate = 44100.0;
        s.sample_count = 44100ull * 60;
        db.create_track(s);
    }
    const fs::path db = engine / "Database2" / "m.db";
    check(ask(db, "PRAGMA journal_mode = " + mode + ";") == mode, mode + ": m.db is in that mode");
    check(ask(db, Title) == "before", mode + ": with its track");
    return db;
}

// m.db as the other program leaves it: their title on the track, written
// on a copy made now.
std::string theirBytes(const fs::path &db)
{
    const fs::path copy = db.parent_path() / "theirs.db";
    fs::copy_file(db, copy, fs::copy_options::overwrite_existing);
    sqlite3 *handle = open(copy);
    sqlite3_exec(handle, "UPDATE Track SET title = 'theirs' WHERE id = 1;", nullptr, nullptr, nullptr);
    sqlite3_close(handle);
    std::string bytes = read(copy);
    fs::remove(copy);
    return bytes;
}

// Seabass's own connection to m.db, kept for the whole save as its writers
// are, and closed by SaveContext::closeWriters().
struct OurConnection
{
    sqlite3 *handle = nullptr;
    ~OurConnection() { sqlite3_close(handle); }
};

// A change that writes m.db, or export.pdb, as `run` says.
class ScriptedChange : public PendingChange
{
public:
    ScriptedChange(QString id, std::string format, std::string file, std::function<ChangeOutcome(SaveContext &)> run)
        : m_id(std::move(id)), m_format(std::move(format)), m_file(std::move(file)), m_run(std::move(run))
    {
    }
    QString id() const override { return m_id; }
    QString description() const override { return "apply " + m_id; }
    QString unit() const override { return "tracks"; }
    QStringList formatsTouched() const override { return {QString::fromStdString(m_format)}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override { return {{m_file, "changed-by-others-test", true}}; }
    ChangeOutcome apply(SaveContext &ctx) override { return m_run(ctx); }

private:
    QString m_id;
    std::string m_format;
    std::string m_file;
    std::function<ChangeOutcome(SaveContext &)> m_run;
};

// Another program that has export.pdb and m.db to itself from Seabass's
// first ask about them, writes `bytes` into m.db in place 300 ms later
// (when there are any), and lets go of both after 800 ms. `log`: it has
// that to itself as well, and does not write it.
class OtherProgram
{
public:
    OtherProgram(fs::path pdb, fs::path db, std::string bytes, fs::path log = {})
        : m_pdb(std::move(pdb)), m_db(std::move(db)), m_log(std::move(log))
    {
        const auto answer = [this](const std::string &path) {
            const fs::path file = pathFromUtf8(path);
            const bool held = m_open && (file == m_pdb || file == m_db || (!m_log.empty() && file == m_log));
            m_asked = m_asked || held;
            return held;
        };
        infrastructure::fileIsOpenForTesting() = answer;
        infrastructure::fileIsUnreadableForTesting() = answer;
        m_thread = std::thread([this, bytes = std::move(bytes)] {
            while (!m_asked && !m_stop) {
                std::this_thread::sleep_for(5ms);
            }
            if (m_asked) {
                std::this_thread::sleep_for(300ms);
                if (!bytes.empty()) {
                    writeInPlace(m_db, bytes);
                    m_wrote = true;
                }
                std::this_thread::sleep_for(500ms);
            }
            m_open = false;
        });
    }
    ~OtherProgram()
    {
        m_stop = true;
        m_thread.join();
        infrastructure::fileIsOpenForTesting() = nullptr;
        infrastructure::fileIsUnreadableForTesting() = nullptr;
    }
    bool wrote() const { return m_wrote; }

private:
    fs::path m_pdb;
    fs::path m_db;
    fs::path m_log;
    std::atomic<bool> m_open{true};
    std::atomic<bool> m_asked{false};
    std::atomic<bool> m_stop{false};
    std::atomic<bool> m_wrote{false};
    std::thread m_thread;
};

// What closing a connection of ours does to m.db once another program wrote
// it in place, in `mode`. `guarded`: the way the end of a save closes it
// (SaveContext::setAsideLogsOfLibrariesChangedByOthers()). Prints what
// happened; returns whether m.db is still theirs and nothing of ours is
// left to play into it.
bool closeAfterTheirWrite(const fs::path &dir, const std::string &mode, bool asideFirst, bool guarded)
{
    fs::remove_all(dir);
    const fs::path db = newEngineLibrary(dir / "Engine Library", mode);
    const std::string theirs = theirBytes(db);
    sqlite3 *ours = open(db);
    sqlite3_exec(ours, "UPDATE Track SET title = 'ours' WHERE id = 1;", nullptr, nullptr, nullptr);
    const fs::path wal = pathFromUtf8(pathToUtf8(db) + "-wal");
    const fs::path journal = pathFromUtf8(pathToUtf8(db) + "-journal");
    const bool walThere = fs::exists(wal) && fs::file_size(wal) > 0;
    writeInPlace(db, theirs);
    std::optional<infrastructure::SqliteHoldShared> guard;
    if (guarded && walThere) {
        guard.emplace(pathToUtf8(db));
        check(guard->error().empty(), mode + ": the guard holds m.db: " + guard->error());
    }
    const auto aside = [&] {
        for (const fs::path &log : {wal, journal, pathFromUtf8(pathToUtf8(db) + "-shm")}) {
            if (fs::exists(log)) {
                fs::rename(log, pathFromUtf8(pathToUtf8(log) + ".seabass-stale"));
            }
        }
    };
    if (asideFirst) {
        aside();
    }
    sqlite3_close(ours);
    const bool closingWrote = read(db) != theirs;
    if (!asideFirst) {
        aside();
    }
    guard.reset();
    const bool stillTheirs = read(db) == theirs;
    const std::string seen = seenByTheNextProgram(db, Title);
    std::cout << "info  " << mode << (asideFirst ? ", log aside, then close" : ", close, then log aside")
              << (guarded ? ", guarded" : "") << ": our -wal " << (walThere ? "had frames" : "had none")
              << ", closing " << (closingWrote ? "WROTE into their m.db" : "left their m.db alone")
              << ", the next program sees \"" << seen << "\"\n";
    return stillTheirs && seen == "theirs";
}

struct Stick
{
    fs::path root;
    fs::path pioneer = root / "PIONEER";
    fs::path engine = root / "Engine Library";
    fs::path pdb = pioneer / "rekordbox" / "export.pdb";
    fs::path db;

    Stick(const std::string &name, const std::string &mode) : root(testing::scratchRoot() / ("seabass_changed_by_others_" + name))
    {
        fs::remove_all(root);
        fs::create_directories(pdb.parent_path());
        std::ofstream(pdb, std::ios::binary) << "pdb before";
        db = newEngineLibrary(engine, mode);
    }
    ~Stick()
    {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    SaveLoopResult save(const std::vector<std::shared_ptr<PendingChange>> &changes) const
    {
        application::CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), {}, pathToQString(pioneer),
                        pathToQString(engine));
        return runSaveLoop(changes, ctx);
    }
};

// The fingerprints the session keeps for Undo Last Save from a save's
// result, as LibraryEditSession::takeFingerprints() makes them.
UndoFingerprints keptForUndo(const SaveLoopResult &result)
{
    UndoFingerprints kept;
    for (const std::string &file : result.recordFiles) {
        const std::string key = application::normalizedPathKey(file);
        if (result.changedDuringSave.contains(key)) {
            infrastructure::UndoFingerprint marked = infrastructure::undoFingerprintUnknown();
            marked.changedSince = true;
            marked.changedDuringSave = true;
            kept.insert_or_assign(key, marked);
        } else if (result.changedBeforeWriting.contains(key)) {
            infrastructure::UndoFingerprint marked = infrastructure::undoFingerprintUnknown();
            marked.changedSince = true;
            kept.insert_or_assign(key, marked);
        } else if (result.unknownBeforeWriting.contains(key)) {
            infrastructure::UndoFingerprint unknown = infrastructure::undoFingerprintUnknown();
            unknown.unknownSince = true;
            kept.insert_or_assign(key, unknown);
        } else if (const auto it = result.afterFingerprints.find(key); it != result.afterFingerprints.end()) {
            kept.insert_or_assign(key, it->second);
        }
    }
    return kept;
}

}  // namespace

int main()
{
    seabass::tests::assumeNothingElseRunning();
    // 1. Closing our connection after their write. In WAL mode the last
    //    connection to close plays its -wal into m.db, in either order: the
    //    file it has open is moved, not taken from it. In rollback mode a
    //    connection with nothing open writes nothing as it closes. Guarded
    //    (a second connection of ours that keeps the database shared and
    //    never checkpoints), nothing of ours reaches their m.db.
    {
        const fs::path dir = testing::scratchRoot() / "seabass_changed_by_others_close";
        bool walWrote = true;
        for (const bool asideFirst : {false, true}) {
            walWrote = !closeAfterTheirWrite(dir, "wal", asideFirst, false) && walWrote;
            check(closeAfterTheirWrite(dir, "delete", asideFirst, false), std::string("rollback mode, ")
                      + (asideFirst ? "log aside first" : "closed first") + ": closing leaves their m.db alone");
            check(closeAfterTheirWrite(dir, "wal", asideFirst, true), std::string("WAL mode, guarded, ")
                      + (asideFirst ? "log aside first" : "closed first") + ": their m.db stays theirs");
        }
        check(walWrote, "WAL mode, unguarded: closing plays our log into their m.db in both orders (what the guard is for)");
        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    // 2. The save.
    for (const std::string mode : {"wal", "delete"}) {
        for (const auto &[theyWrite, logHeld] : {std::pair{true, false}, std::pair{false, false}, std::pair{true, true}}) {
            // 2. A log they had to themselves as well may be theirs: it stays
            //    where it is, and that is said, as after a rollback.
            if (logHeld && mode != "wal") {
                continue;
            }
            const std::string what = mode + (theyWrite ? ", m.db written while the save waited" : ", nobody else writes m.db")
                                     + (logHeld ? ", m.db-wal held by them too" : "");
            const Stick stick("save_" + mode + (theyWrite ? "_theirs" : "_alone") + (logHeld ? "_log" : ""), mode);
            const std::string theirs = theyWrite ? theirBytes(stick.db) : std::string();
            std::unique_ptr<OtherProgram> other;
            bool walHadOurs = false;
            const SaveLoopResult result = stick.save({
                std::make_shared<ScriptedChange>("engine", "engine", pathToUtf8(stick.db), [&](SaveContext &ctx) {
                    auto &ours = ctx.shared<OurConnection>("changed-by-others-test:m.db", [&] {
                        auto made = std::make_unique<OurConnection>();
                        made->handle = open(stick.db);
                        return made;
                    });
                    const bool wrote = sqlite3_exec(ours.handle, "UPDATE Track SET title = 'ours' WHERE id = 1;", nullptr,
                                                    nullptr, nullptr) == SQLITE_OK;
                    const fs::path wal = pathFromUtf8(pathToUtf8(stick.db) + "-wal");
                    walHadOurs = fs::exists(wal) && fs::file_size(wal) > 0;
                    return wrote ? ChangeOutcome::success() : ChangeOutcome::failure("m.db not written");
                }),
                std::make_shared<ScriptedChange>("pdb", "rekordbox", pathToUtf8(stick.pdb), [&](SaveContext &) {
                    other = std::make_unique<OtherProgram>(stick.pdb, stick.db, theirs,
                                                           logHeld ? pathFromUtf8(pathToUtf8(stick.db) + "-wal") : fs::path());
                    return infrastructure::writeFileDurablyAtomic(pathToUtf8(stick.pdb), "pdb after")
                        ? ChangeOutcome::success()
                        : ChangeOutcome::failure("export.pdb not written");
                }),
            });
            const bool wrote = other && other->wrote();
            other.reset();
            const QString said = result.warning;
            check(result.error.isEmpty() && result.appliedIds.size() == 2, what + ": the save landed: " + result.error.toStdString());
            check(read(stick.pdb) == "pdb after", what + ": export.pdb is written");
            if (mode == "wal") {
                check(walHadOurs, what + ": our connection left its write in m.db-wal");
            }
            const fs::path wal = pathFromUtf8(pathToUtf8(stick.db) + "-wal");
            const fs::path journal = pathFromUtf8(pathToUtf8(stick.db) + "-journal");
            const fs::path stale = pathFromUtf8(pathToUtf8(wal) + ".seabass-stale");
            if (!theyWrite) {
                check(!said.contains(QStringLiteral("Another program")), what + ": nothing is said of another program: " + said.toStdString());
                check(!fs::exists(stale), what + ": no log is moved aside");
                check(seenByTheNextProgram(stick.db, Title) == "ours", what + ": m.db has the save's write");
                continue;
            }
            check(wrote, what + ": the other program wrote m.db in the wait");
            const QString expected = QStringLiteral(
                "Another program changed the Engine library during this save, so some of these changes may be missing "
                "there. Close rekordbox and Engine DJ, then check the library in Library Health. Undo Last Save brings "
                "back the library from before this save, but also removes what the other program wrote.");
            check(said.contains(expected), what + ": the save says so: " + said.toStdString());
            check(read(stick.db) == theirs, what + ": m.db is as the other program left it");
            if (logHeld) {
                check(fs::exists(wal) && fs::file_size(wal) > 0 && !fs::exists(stale), what + ": the log stays beside it");
                check(said.contains(QStringLiteral(
                          "The log beside the Engine library may be an older one, so the next program that opens it may "
                          "call it damaged.")),
                      what + ": and that is said: " + said.toStdString());
                continue;
            }
            check(seenByTheNextProgram(stick.db, Title) == "theirs", what + ": and the next program to open it finds their write");
            const bool logBeside = (fs::exists(wal) && fs::file_size(wal) > 0) || fs::exists(journal);
            check(!logBeside, what + ": no log of ours is left beside it");
            if (mode == "wal") {
                check(fs::exists(stale), what + ": ours is kept aside as m.db-wal.seabass-stale");
                check(result.notes.join(' ').contains(QStringLiteral("m.db-wal.seabass-stale")),
                      what + ": and that is named in the details: " + result.notes.join(" | ").toStdString());
            }
            // Nothing the save keeps vouches for m.db as its own.
            const UndoFingerprints kept = keptForUndo(result);
            const std::string key = application::normalizedPathKey(pathToUtf8(stick.db));
            const auto fingerprint = kept.find(key);
            check(fingerprint == kept.end()
                      || infrastructure::compareUndoFingerprintWithFile(fingerprint->second, stick.db)
                             != infrastructure::UndoFingerprintVerdict::Same,
                  what + ": no fingerprint for Undo vouches for m.db as the save's");
            const auto whole = infrastructure::undoWholeHashOfFile(stick.db);
            bool recorded = false;
            if (const auto it = result.cutOffWrites.wholes.find(key); whole && it != result.cutOffWrites.wholes.end()) {
                for (const std::string &hash : it->second) {
                    recorded = recorded || hash == *whole;
                }
            }
            check(!recorded, what + ": nor does the record of what the save wrote");
            // Undo Last Save asks before it replaces their library.
            const SaveLoopResult undone = stick.save({std::make_shared<RestoreBackupsChange>(result.backups, kept)});
            check(!undone.error.isEmpty() && undone.undoAsk.contains(key),
                  what + ": Undo Last Save asks about m.db first: " + undone.error.toStdString());
            std::cout << "info  " << what << ", Undo Last Save asks: " << undone.error.toStdString() << "\n";
            check(read(stick.db) == theirs, what + ": and leaves it as it is until then");
        }
    }

    std::cout << (failures == 0 ? "all passed" : std::to_string(failures) + " FAILED") << "\n";
    return failures == 0 ? 0 : 1;
}
