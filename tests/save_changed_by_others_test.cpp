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
// fileIsOpenForTesting() and fileIsUnreadableForTesting(), and that it
// shares a file from whoHasOpenForTesting().

#include <QString>
#include <QStringList>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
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
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/engine/engine_blob_check.hpp"
#include "infrastructure/engine/engine_import_state.hpp"
#include "infrastructure/file_holders.hpp"
#include "infrastructure/own_checkpoint.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/sqlite_hold_shared.hpp"
#include "infrastructure/undo_fingerprint.hpp"
#include "infrastructure/unreadable_for_testing.hpp"
#include "nothing_else_running.hpp"
#include "one_time_step.hpp"
#include "onelibrary_sql_apart.hpp"
#include "read_stops.hpp"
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

// The same with export.pdb in it too, which a rollback puts back first, or
// last.
class ScriptedChangeOfBoth : public ScriptedChange
{
public:
    ScriptedChangeOfBoth(QString id, std::string db, std::string pdb, bool pdbBackFirst, std::function<ChangeOutcome(SaveContext &)> run)
        : ScriptedChange(std::move(id), "engine", db, std::move(run)), m_first(pdbBackFirst ? db : pdb), m_second(pdbBackFirst ? pdb : db)
    {
    }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override
    {
        return {{m_first, "changed-by-others-test", true}, {m_second, "changed-by-others-test", true}};
    }

private:
    std::string m_first;
    std::string m_second;
};

// Another program that has the files `held` to itself, with no sharing, and
// the files `shared` open as SQLite opens them, from Seabass's first ask
// about one it holds; does `act` 300 ms later, and lets go of them after
// 800 ms. What it does to a file it does not hold, it does as a program that
// shares it: through SQLite, or in place.
//
// What it shares can be read, and Windows names it among those that have
// the file open (whoHasOpen(): Others). That is how it is on Windows beside
// a connection of Seabass's (measured on NTFS, FAT32 and exFAT, #543): an
// open that shares with nobody is refused while SQLite has the file open,
// and SQLite cannot open a file another program has that way. So a library
// file is held with no sharing only where no connection of ours is open.
class OtherProgram
{
public:
    // `sharesFromAct`: it opens what it shares only as it acts, after
    // Seabass's first look, and keeps it open for as long as it lives.
    OtherProgram(std::vector<fs::path> held, std::vector<fs::path> shared, std::function<bool()> act, bool sharesFromAct = false)
        : m_held(std::move(held)), m_shared(std::move(shared)), m_keepsShared(sharesFromAct), m_sharing(!sharesFromAct)
    {
        const auto answer = [this](const std::string &path) {
            const fs::path file = pathFromUtf8(path);
            const bool held = m_open && std::find(m_held.begin(), m_held.end(), file) != m_held.end();
            m_asked = m_asked || held;
            return held;
        };
        infrastructure::fileIsOpenForTesting() = answer;
        infrastructure::fileIsUnreadableForTesting() = answer;
        infrastructure::whoHasOpenForTesting() = [this](const std::string &path) -> std::optional<infrastructure::FileHolders> {
            if ((!m_open && !m_keepsShared) || !m_sharing || std::find(m_shared.begin(), m_shared.end(), pathFromUtf8(path)) == m_shared.end()) {
                return std::nullopt;
            }
            return infrastructure::FileHolders{infrastructure::FileHolders::Answer::Others, {}};
        };
        m_thread = std::thread([this, act = std::move(act)] {
            while (!m_asked && !m_stop) {
                std::this_thread::sleep_for(5ms);
            }
            if (m_asked) {
                std::this_thread::sleep_for(300ms);
                m_sharing = true;
                m_wrote = act && act();
                std::this_thread::sleep_for(500ms);
            }
            m_open = false;
        });
    }
    OtherProgram(std::vector<fs::path> held, std::function<bool()> act) : OtherProgram(std::move(held), {}, std::move(act)) {}
    // How it has m.db, and its log where one is given.
    enum class Has { Shared, Alone };
    // Has export.pdb to itself, and m.db as `has` says, and writes `bytes`
    // into m.db in place (when there are any), at the size m.db has then.
    // `log`: it has that as well, and does not write it.
    OtherProgram(const fs::path &pdb, const fs::path &db, std::string bytes, const fs::path &log = {}, Has has = Has::Shared)
        : OtherProgram(has == Has::Alone ? withLog({pdb, db}, log) : std::vector<fs::path>{pdb},
                       has == Has::Shared ? withLog({db}, log) : std::vector<fs::path>{},
                       [this, db, bytes = std::move(bytes)] {
                           if (bytes.empty()) {
                               return false;
                           }
                           m_sameSize = fs::file_size(db) == bytes.size();
                           writeInPlace(db, bytes);
                           return true;
                       })
    {
    }
    ~OtherProgram()
    {
        m_stop = true;
        m_thread.join();
        infrastructure::fileIsOpenForTesting() = nullptr;
        infrastructure::fileIsUnreadableForTesting() = nullptr;
        infrastructure::whoHasOpenForTesting() = nullptr;
    }
    bool wrote() const { return m_wrote; }
    // It wrote m.db at the size m.db had: only the content tells.
    bool wroteSameSize() const { return m_wrote && m_sameSize; }

private:
    static std::vector<fs::path> withLog(std::vector<fs::path> files, const fs::path &log)
    {
        if (!log.empty()) {
            files.push_back(log);
        }
        return files;
    }
    std::vector<fs::path> m_held;
    std::vector<fs::path> m_shared;
    const bool m_keepsShared;
    std::atomic<bool> m_sharing;
    std::atomic<bool> m_open{true};
    std::atomic<bool> m_asked{false};
    std::atomic<bool> m_stop{false};
    std::atomic<bool> m_wrote{false};
    std::atomic<bool> m_sameSize{false};
    std::thread m_thread;
};

// Runs `sql` on `db` through a connection of its own, as another program
// that shares the database does; whether it went through.
bool throughSqlite(const fs::path &db, const std::string &sql)
{
    sqlite3 *handle = open(db);
    sqlite3_busy_timeout(handle, 2000);
    const bool done = sqlite3_exec(handle, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK;
    if (!done) {
        std::cout << "info  the other program's " << sql << " failed: " << sqlite3_errmsg(handle) << "\n";
    }
    sqlite3_close(handle);
    return done;
}

// What closing a connection of ours does to m.db once another program wrote
// it in place, in `mode`. `guarded`: the way the end of a save closes it
// (SaveContext::setAsideLogsOfLibrariesChangedByOthers()): a hold that keeps
// the database shared and never checkpoints is closed last. The logs are
// moved aside only after every connection of ours is closed, as Windows
// refuses to rename a file that is open. Prints what happened; returns
// whether m.db is still theirs and nothing of ours is left to play into it.
bool closeAfterTheirWrite(const fs::path &dir, const std::string &mode, bool guarded)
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
    sqlite3_close(ours);
    const bool closingWrote = read(db) != theirs;
    guard.reset();
    const bool walStayed = fs::exists(wal) && fs::file_size(wal) > 0;
    for (const fs::path &log : {wal, journal, pathFromUtf8(pathToUtf8(db) + "-shm")}) {
        if (fs::exists(log)) {
            fs::rename(log, pathFromUtf8(pathToUtf8(log) + ".seabass-stale"));
        }
    }
    const bool stillTheirs = read(db) == theirs;
    const std::string seen = seenByTheNextProgram(db, Title);
    std::cout << "info  " << mode << (guarded ? ", guarded" : "") << ": our -wal " << (walThere ? "had frames" : "had none")
              << ", closing " << (closingWrote ? "WROTE into their m.db" : "left their m.db alone") << ", the -wal "
              << (walStayed ? "stayed" : "went") << ", the next program sees \"" << seen << "\"\n";
    return stillTheirs && seen == "theirs" && (!guarded || !walThere || walStayed);
}

// What Seabass's save log on the stick says.
std::string stickLog(const fs::path &root)
{
    return read(pathFromUtf8(infrastructure::backup::operationLogForStickRoot(pathToUtf8(root))));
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
    // The three libraries of tests/fixtures/anonymized_library.
    explicit Stick(const std::string &name) : root(testing::scratchRoot() / ("seabass_changed_by_others_" + name))
    {
        fs::remove_all(root);
        fs::create_directories(root);
        const fs::path fixture = pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library";
        fs::copy(fixture / "rekordbox", pioneer, fs::copy_options::recursive);
        fs::copy(fixture / "engine", engine, fs::copy_options::recursive);
        db = engine / "Database2" / "m.db";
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


// A save as the round of #514 has it: Seabass writes m.db through its own
// connection, kept open as its writers are, then waits for export.pdb, which
// `other` holds; `other` is made when that wait begins.
SaveLoopResult saveWhileAnotherActs(const Stick &stick, const std::function<std::unique_ptr<OtherProgram>()> &other,
                                    bool *walHadOurs = nullptr, std::string ourWrite = {})
{
    if (ourWrite.empty()) {
        ourWrite = "UPDATE Track SET title = 'ours' WHERE id = 1;";
    }
    std::unique_ptr<OtherProgram> running;
    const std::string pdbBefore = read(stick.pdb);
    SaveLoopResult result = stick.save({
        std::make_shared<ScriptedChange>("engine", "engine", pathToUtf8(stick.db), [&](SaveContext &ctx) {
            auto &ours = ctx.shared<OurConnection>("changed-by-others-test:m.db", [&] {
                auto made = std::make_unique<OurConnection>();
                made->handle = open(stick.db);
                return made;
            });
            const bool wrote = sqlite3_exec(ours.handle, ourWrite.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK;
            const fs::path wal = pathFromUtf8(pathToUtf8(stick.db) + "-wal");
            if (walHadOurs) {
                *walHadOurs = fs::exists(wal) && fs::file_size(wal) > 0;
            }
            return wrote ? ChangeOutcome::success() : ChangeOutcome::failure("m.db not written");
        }),
        std::make_shared<ScriptedChange>("pdb", "rekordbox", pathToUtf8(stick.pdb), [&](SaveContext &) {
            running = other();
            return infrastructure::writeFileDurablyAtomic(pathToUtf8(stick.pdb), pdbBefore)
                ? ChangeOutcome::success()
                : ChangeOutcome::failure("export.pdb not written");
        }),
    });
    running.reset();
    return result;
}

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

// The change that writes m.db through Seabass's own connection, kept open as
// its writers are.
std::shared_ptr<PendingChange> ourEngineWrite(const Stick &stick, bool *walHadOurs)
{
    return std::make_shared<ScriptedChange>("engine", "engine", pathToUtf8(stick.db), [&stick, walHadOurs](SaveContext &ctx) {
        auto &ours = ctx.shared<OurConnection>("changed-by-others-test:m.db", [&] {
            auto made = std::make_unique<OurConnection>();
            made->handle = open(stick.db);
            return made;
        });
        const bool wrote =
            sqlite3_exec(ours.handle, "UPDATE Track SET title = 'ours' WHERE id = 1;", nullptr, nullptr, nullptr) == SQLITE_OK;
        const fs::path wal = pathFromUtf8(pathToUtf8(stick.db) + "-wal");
        *walHadOurs = fs::exists(wal) && fs::file_size(wal) > 0;
        return wrote ? ChangeOutcome::success() : ChangeOutcome::failure("m.db not written");
    });
}

// A save of `first`, then of export.pdb, which `other` holds; `other` is made
// when that wait begins. `cancel`: the person presses Cancel once `other` has
// acted, which ends the wait as the session's does (LibraryEditSession), so
// export.pdb is not written, that change fails and the save goes back.
SaveLoopResult saveWithAWait(const Stick &stick, std::shared_ptr<PendingChange> first,
                             const std::function<std::unique_ptr<OtherProgram>()> &other, bool cancel, bool *acted)
{
    std::unique_ptr<OtherProgram> running;
    SaveLoopResult result = stick.save({
        std::move(first),
        std::make_shared<ScriptedChange>("pdb", "rekordbox", pathToUtf8(stick.pdb), [&](SaveContext &) {
            running = other();
            std::optional<infrastructure::WaitForOpenFiles> cancelled;
            if (cancel) {
                cancelled.emplace([&](const std::string &) { return !running->wrote(); }, [] {});
            }
            return infrastructure::writeFileDurablyAtomic(pathToUtf8(stick.pdb), "pdb after")
                ? ChangeOutcome::success()
                : ChangeOutcome::failure("export.pdb not written: the wait for it was cancelled");
        }),
    });
    *acted = running && running->wrote();
    running.reset();
    return result;
}

// #514's own warning out of all a save says, which other warnings join
// with "; ".
QString warning514(const QString &said)
{
    const qsizetype from = said.indexOf(QStringLiteral("Another program changed"));
    return from < 0 ? QString() : said.mid(from).section(QStringLiteral("; "), 0, 0);
}

// The sentences of #514's warning (review round 2, S2), for `library`.
QString logStays(const QString &library)
{
    return QStringLiteral("A change log is still beside %1 and may no longer fit it.").arg(library);
}
const QString undoToBeSafe = QStringLiteral(
    "To be safe, press Undo Last Save before you save again; it also removes what the other program wrote.");

// A copy of exportLibrary.db with its -wal, read as the next program that
// opens it reads it.
std::string oneLibrarySeenNext(const fs::path &library, const std::string &sql)
{
    const fs::path dir = library.parent_path().parent_path() / "seen";
    fs::remove_all(dir);
    fs::create_directories(dir);
    for (const char *suffix : {"", "-wal"}) {
        const fs::path from = pathFromUtf8(pathToUtf8(library) + suffix);
        if (fs::exists(from)) {
            fs::copy_file(from, pathFromUtf8(pathToUtf8(dir / library.filename()) + suffix));
        }
    }
    const std::string db = pathToUtf8(dir / library.filename());
    const std::string integrity = testing::oneLibrarySqlApart(db, "PRAGMA integrity_check;", false);
    const std::string answer = testing::oneLibrarySqlApart(db, sql, false);
    fs::remove_all(dir);
    return integrity == "ok" ? answer : "damaged: " + integrity;
}

}  // namespace

int main()
{
    seabass::tests::assumeNothingElseRunning();
    // 1. Closing our connection after their write. In WAL mode the last
    //    connection to close plays its -wal into m.db. In rollback mode a
    //    connection with nothing open writes nothing as it closes. Guarded
    //    (a second connection of ours that keeps the database shared and
    //    never checkpoints, closed last), nothing of ours reaches their m.db
    //    and the -wal stays where it was until it is moved.
    {
        const fs::path dir = testing::scratchRoot() / "seabass_changed_by_others_close";
        check(!closeAfterTheirWrite(dir, "wal", false),
              "WAL mode, unguarded: closing plays our log into their m.db (what the guard is for)");
        check(closeAfterTheirWrite(dir, "delete", false), "rollback mode: closing leaves their m.db alone");
        check(closeAfterTheirWrite(dir, "wal", true), "WAL mode, guarded: their m.db stays theirs, and the log stays");
        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    // 2. The save. The other program shares m.db, as it can only do beside
    //    our connection on Windows; where its write leaves m.db's time
    //    (`how` "step": every file in one two-second step, as on FAT and
    //    exFAT, #543) its content tells. With our log beside a database that
    //    another program shares, the log stays, and that is said.
    //    "alone": no connection of ours is open, and the other program has
    //    m.db to itself with no sharing, so the log of ours there is of an
    //    older database and goes aside.
    for (const std::string how : {"", "alone", "step"}) {
    for (const std::string mode : {"wal", "delete"}) {
        for (const auto &[theyWrite, logHeld] : {std::pair{true, false}, std::pair{false, false}, std::pair{true, true}}) {
            // 2. A log they had to themselves as well may be theirs: it stays
            //    where it is, and that is said, as after a rollback.
            if (logHeld && mode != "wal") {
                continue;
            }
            if (!how.empty() && (!theyWrite || logHeld || (how != "step" && mode != "wal"))) {
                continue;
            }
            const std::string what = mode + (theyWrite ? ", m.db written while the save waited" : ", nobody else writes m.db")
                                     + (logHeld ? ", m.db-wal held by them too" : "")
                                     + (how == "alone"  ? ", held with no sharing and no connection of ours open"
                                        : how == "step" ? ", every file in one time step"
                                                        : "");
            const bool heldAlone = how == "alone";
            std::optional<testing::OneTimeStep> step;
            if (how == "step") {
                step.emplace(1s);
            }
            const Stick stick("save_" + mode + (theyWrite ? "_theirs" : "_alone") + (logHeld ? "_log" : "") + how, mode);
            const std::string theirs = theyWrite ? theirBytes(stick.db) : std::string();
            std::unique_ptr<OtherProgram> other;
            bool walHadOurs = false;
            const SaveLoopResult result = stick.save({
                std::make_shared<ScriptedChange>("engine", "engine", pathToUtf8(stick.db), [&](SaveContext &ctx) {
                    const char *sql = "UPDATE Track SET title = 'ours' WHERE id = 1;";
                    bool wrote = false;
                    if (how == "alone") {
                        // Closed again before the wait, and its -wal left as
                        // it is: a program that shared m.db then kept the
                        // close from checkpointing.
                        sqlite3 *once = open(stick.db);
                        wrote = sqlite3_exec(once, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
                        const infrastructure::SqliteHoldShared theirReader(pathToUtf8(stick.db));
                        check(theirReader.error().empty(), what + ": their reader shares m.db: " + theirReader.error());
                        sqlite3_close(once);
                    } else {
                        auto &ours = ctx.shared<OurConnection>("changed-by-others-test:m.db", [&] {
                            auto made = std::make_unique<OurConnection>();
                            made->handle = open(stick.db);
                            return made;
                        });
                        wrote = sqlite3_exec(ours.handle, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
                    }
                    const fs::path wal = pathFromUtf8(pathToUtf8(stick.db) + "-wal");
                    walHadOurs = fs::exists(wal) && fs::file_size(wal) > 0;
                    return wrote ? ChangeOutcome::success() : ChangeOutcome::failure("m.db not written");
                }),
                std::make_shared<ScriptedChange>("pdb", "rekordbox", pathToUtf8(stick.pdb), [&](SaveContext &) {
                    other = std::make_unique<OtherProgram>(stick.pdb, stick.db, theirs,
                                                           logHeld ? pathFromUtf8(pathToUtf8(stick.db) + "-wal") : fs::path(),
                                                           heldAlone ? OtherProgram::Has::Alone : OtherProgram::Has::Shared);
                    return infrastructure::writeFileDurablyAtomic(pathToUtf8(stick.pdb), "pdb after")
                        ? ChangeOutcome::success()
                        : ChangeOutcome::failure("export.pdb not written");
                }),
            });
            const bool wrote = other && other->wrote();
            const bool sameSize = other && other->wroteSameSize();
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
            if (how == "step") {
                check(sameSize, what + ": at the size m.db had, so only its content tells");
            }
            const QString happened = QStringLiteral(
                "Another program changed the Engine library during this save, so some of these changes may be missing "
                "there.");
            const QString expected = happened + QStringLiteral(
                " Close rekordbox and Engine DJ before you save again. Undo Last Save brings back the library from "
                "before this save, but also removes what the other program wrote.");
            check(!warning514(said).contains(QStringLiteral("Library Health")),
                  what + ": nothing sends the person to Library Health, which does not look for damage: " + said.toStdString());
            check(read(stick.db) == theirs, what + ": m.db is as the other program left it");
            if (logHeld || (mode == "wal" && !heldAlone)) {
                check(fs::exists(wal) && fs::file_size(wal) > 0 && !fs::exists(stale), what + ": the log stays beside it");
                check(said.contains(happened + QStringLiteral(" Close rekordbox and Engine DJ. ")
                                    + logStays(QStringLiteral("the Engine library")) + QLatin1Char(' ') + undoToBeSafe),
                      what + ": and that is said, with Undo once: " + said.toStdString());
                check(warning514(said).count(QStringLiteral("Undo Last Save")) == 1, what + ": Undo Last Save named once");
                continue;
            }
            check(said.contains(expected), what + ": the save says so: " + said.toStdString());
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
    }

    // 2b. Whether each page that differs from the save's copy is one its own
    //     log holds: SQLite checkpoints that log into m.db by itself (#543).
    {
        const fs::path dir = testing::scratchRoot() / "seabass_changed_by_others_pages";
        fs::remove_all(dir);
        const fs::path db = newEngineLibrary(dir / "Engine Library", "wal");
        const fs::path wal = pathFromUtf8(pathToUtf8(db) + "-wal");
        const fs::path copy = dir / "copy.db";
        fs::copy_file(db, copy);
        const auto is = [&](bool ours, const std::string &what) {
            check(infrastructure::onlyItsLogChanged(db, copy) == ours, "changed pages, " + what + (ours ? ": all its log's" : ": not told to be its log's"));
        };
        const auto flipLastByte = [&] {
            std::string bytes = read(db);
            bytes.back() = static_cast<char>(bytes.back() ^ 0x55);
            writeInPlace(db, bytes);
        };
        is(false, "with no log to tell by");
        sqlite3 *ours = open(db);
        const auto run = [&](const char *sql) {
            const bool done = sqlite3_exec(ours, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
            check(done, std::string("changed pages: ") + sql + ": " + sqlite3_errmsg(ours));
        };
        run("UPDATE Track SET title = 'ours' WHERE id = 1;");
        check(read(db) == read(copy), "changed pages: our write is only in the log");
        is(true, "none differs");
        flipLastByte();
        is(false, "one written by another program");
        flipLastByte();
        run("PRAGMA wal_checkpoint(PASSIVE);");
        check(read(db) != read(copy), "changed pages: our checkpoint wrote m.db");
        is(true, "our own checkpoint");
        {
            // The same database and log aside, with one thing changed in them.
            const fs::path aside = dir / "aside.db";
            const fs::path asideLog = pathFromUtf8(pathToUtf8(aside) + "-wal");
            const std::string log = read(wal);
            const std::size_t pageSize = (static_cast<unsigned char>(log[8]) << 24) + (static_cast<unsigned char>(log[9]) << 16)
                + (static_cast<unsigned char>(log[10]) << 8) + static_cast<unsigned char>(log[11]);
            const auto isAside = [&](bool ours, const std::string &what, const std::string &more, const std::function<void(char *frame)> &change) {
                std::string changed = log;
                for (std::size_t at = 32; at + 24 + pageSize <= changed.size(); at += 24 + pageSize) {
                    change(changed.data() + at);
                }
                std::ofstream(aside, std::ios::binary) << read(db) << more;
                std::ofstream(asideLog, std::ios::binary) << changed;
                check(infrastructure::onlyItsLogChanged(aside, copy) == ours, "changed pages, aside, " + what);
            };
            isAside(true, "as they are: all its log's", {}, [](char *) {});
            isAside(false, "never committed: not told to be its log's", {}, [](char *frame) { std::fill(frame + 4, frame + 8, '\0'); });
            isAside(false, "left in the log from an earlier round: not told to be its log's", {}, [](char *frame) { frame[8] ^= 1; });
            isAside(false, "a page more, which no log holds: not told to be its log's", std::string(pageSize, 'x'), [](char *) {});
        }
        flipLastByte();
        is(false, "our own checkpoint and another program's write");
        flipLastByte();
        {
            // Its end belongs to neither.
            const std::string bytes = read(db);
            fs::resize_file(db, bytes.size() - 100);
            is(false, "a length that is no number of pages");
            writeInPlace(db, bytes);
        }
        // The log is started over: what it held before is in m.db alone.
        run("UPDATE Track SET artist = 'ours' WHERE id = 1;");
        is(false, "a log started over since");
        check(fs::file_size(wal) > 0, "changed pages: with something in it");
        sqlite3_close(ours);
        // A connection that closes takes its log in and removes it, and the
        // next one's log starts anew: it knows nothing of what went in.
        check(!fs::exists(wal), "changed pages: the log went with its connection");
        ours = open(db);
        run("UPDATE Track SET title = 'ours again' WHERE id = 1;");
        is(false, "a connection's that closed before the log's");
        sqlite3_close(ours);
        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    // 2c. As "alone", in one time step: m.db can't be read while the other
    //     program has it, and its time says nothing after (#543). Its content
    //     then does, by the save's copy and its log. What isn't proven isn't
    //     claimed.
    enum class In { Nothing, OurCheckpoint, EarlierChange, TheirWrite, Both };
    for (const auto &[in, name] : {std::pair<In, std::string>{In::Nothing, "nothing written"},
                                   std::pair<In, std::string>{In::OurCheckpoint, "our own log checkpointed into it"},
                                   std::pair<In, std::string>{In::EarlierChange, "an earlier change's log taken in as it closed"},
                                   std::pair<In, std::string>{In::TheirWrite, "written by the other program"},
                                   std::pair<In, std::string>{In::Both, "our own log checkpointed into it, and written by the other program"}}) {
        const std::string what = "m.db held with no sharing in one time step, " + name;
        const bool theyWrite = in == In::TheirWrite || in == In::Both;
        const testing::OneTimeStep step(1s);
        const Stick stick("one_step_alone_" + std::to_string(static_cast<int>(in)), "wal");
        const std::string before = read(stick.db);
        std::unique_ptr<OtherProgram> other;
        std::string expected;
        const std::string artist = "SELECT artist FROM Track WHERE id = 1;";
        const SaveLoopResult result = stick.save({
            std::make_shared<ScriptedChange>("earlier", "engine", pathToUtf8(stick.db), [&](SaveContext &) {
                if (in != In::EarlierChange) {
                    return ChangeOutcome::success();
                }
                sqlite3 *first = open(stick.db);
                const bool wrote = sqlite3_exec(first, "UPDATE Track SET artist = 'ours' WHERE id = 1;", nullptr, nullptr, nullptr) == SQLITE_OK;
                sqlite3_close(first);
                check(!fs::exists(pathFromUtf8(pathToUtf8(stick.db) + "-wal")), what + ": the earlier change's log is gone");
                return wrote ? ChangeOutcome::success() : ChangeOutcome::failure("m.db not written");
            }),
            std::make_shared<ScriptedChange>("engine", "engine", pathToUtf8(stick.db), [&](SaveContext &) {
                sqlite3 *once = open(stick.db);
                const bool wrote = sqlite3_exec(once, "UPDATE Track SET title = 'ours' WHERE id = 1;", nullptr, nullptr, nullptr) == SQLITE_OK;
                if (in == In::OurCheckpoint || in == In::Both) {
                    sqlite3_exec(once, "PRAGMA wal_checkpoint(PASSIVE);", nullptr, nullptr, nullptr);
                }
                const infrastructure::SqliteHoldShared theirReader(pathToUtf8(stick.db));
                sqlite3_close(once);
                return wrote ? ChangeOutcome::success() : ChangeOutcome::failure("m.db not written");
            }),
            std::make_shared<ScriptedChange>("pdb", "rekordbox", pathToUtf8(stick.pdb), [&](SaveContext &) {
                expected = read(stick.db);
                check((expected != before) == (in == In::OurCheckpoint || in == In::EarlierChange || in == In::Both),
                      what + ": the precondition of m.db");
                if (in == In::TheirWrite) {
                    expected = theirBytes(stick.db);
                } else if (in == In::Both) {
                    expected.back() = static_cast<char>(expected.back() ^ 0x55);
                }
                other = std::make_unique<OtherProgram>(stick.pdb, stick.db, theyWrite ? expected : std::string(), fs::path(),
                                                       OtherProgram::Has::Alone);
                return infrastructure::writeFileDurablyAtomic(pathToUtf8(stick.pdb), "pdb after")
                    ? ChangeOutcome::success()
                    : ChangeOutcome::failure("export.pdb not written");
            }),
        });
        check(other && other->wroteSameSize() == theyWrite, what + ": at the size m.db had");
        other.reset();
        const fs::path wal = pathFromUtf8(pathToUtf8(stick.db) + "-wal");
        const fs::path stale = pathFromUtf8(pathToUtf8(wal) + ".seabass-stale");
        check(result.error.isEmpty() && result.appliedIds.size() == 3, what + ": the save landed: " + result.error.toStdString());
        check(read(stick.pdb) == "pdb after" && read(stick.db) == expected, what + ": export.pdb is written, and m.db left as it is");
        if (!theyWrite && in != In::EarlierChange) {
            check(!result.warning.contains(QStringLiteral("nother program")), what + ": nothing is said: " + result.warning.toStdString());
            check(!fs::exists(stale) && fs::exists(wal), what + ": the log stays where it is");
            check(seenByTheNextProgram(stick.db, Title) == "ours", what + ": m.db has the save's write");
            continue;
        }
        const QString happened = QStringLiteral(
            "Another program had the Engine library open during this save and may have changed it, so some of these changes "
            "may be missing there. Close rekordbox and Engine DJ");
        check(result.warning.contains(happened), what + ": the save says what it knows: " + result.warning.toStdString());
        check(result.warning.contains(QStringLiteral("removes anything the other program wrote.")),
              what + ": and what Undo Last Save would remove: " + result.warning.toStdString());
        check(!result.warning.contains(QStringLiteral("nother program changed")) && !stickLog(stick.root).contains("was changed by another"),
              what + ": and claims no more");
        check(!fs::exists(stale) && fs::exists(wal) && fs::file_size(wal) > 0, what + ": the log stays, it may hold what landed");
        check(result.warning.contains(logStays(QStringLiteral("the Engine library"))),
              what + ": and that is said: " + result.warning.toStdString());
        // Nothing the save keeps vouches for m.db as its own.
        const std::string key = application::normalizedPathKey(pathToUtf8(stick.db));
        const UndoFingerprints kept = keptForUndo(result);
        const auto fingerprint = kept.find(key);
        check(fingerprint == kept.end()
                  || infrastructure::compareUndoFingerprintWithFile(fingerprint->second, stick.db)
                         != infrastructure::UndoFingerprintVerdict::Same,
              what + ": no fingerprint for Undo vouches for m.db as the save's");
        const auto whole = infrastructure::undoWholeHashOfFile(stick.db);
        const auto written = result.cutOffWrites.wholes.find(key);
        check(whole && (written == result.cutOffWrites.wholes.end()
                        || std::find(written->second.begin(), written->second.end(), *whole) == written->second.end()),
              what + ": nor does the record of what the save wrote");
        const SaveLoopResult undone = stick.save({std::make_shared<RestoreBackupsChange>(result.backups, kept)});
        check(!undone.error.isEmpty() && undone.undoAsk.contains(key), what + ": Undo Last Save asks first: " + undone.error.toStdString());
        check(read(stick.db) == expected, what + ": and leaves m.db until then");
        if (in == In::EarlierChange) {
            // Last: the next program takes the log in.
            check(seenByTheNextProgram(stick.db, Title) == "ours" && seenByTheNextProgram(stick.db, artist) == "ours",
                  what + ": the next program finds both changes");
        }
    }

    // 2d. One change meets a damaged row and goes back alone, and the other
    //     program has m.db so while export.pdb goes back. What m.db holds
    //     then is what this rollback puts there, not what it held before the
    //     save: an earlier write is in it, and another in the log that goes
    //     back (#543).
    for (const bool pdbFirst : {true, false}) {
        const std::string what = std::string("m.db held with no sharing in one time step, while a change goes back, export.pdb ")
                                 + (pdbFirst ? "first" : "last");
        const testing::OneTimeStep step(1s);
        const Stick stick(pdbFirst ? "one_step_rollback_first" : "one_step_rollback_last", "wal");
        std::unique_ptr<OtherProgram> other;
        const auto run = [](sqlite3 *db, const char *sql) { return sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK; };
        // As a player's or another program's reader does: the log outlives
        // the connection that wrote it.
        const auto intoTheLog = [&](const char *sql) {
            sqlite3 *once = open(stick.db);
            const bool wrote = run(once, sql);
            const infrastructure::SqliteHoldShared theirReader(pathToUtf8(stick.db));
            sqlite3_close(once);
            return wrote;
        };
        const std::string pdbBefore = read(stick.pdb);
        const SaveLoopResult result = stick.save({
            std::make_shared<ScriptedChange>("landed", "engine", pathToUtf8(stick.db), [&](SaveContext &) {
                sqlite3 *first = open(stick.db);
                const bool wrote = run(first, "UPDATE Track SET artist = 'landed' WHERE id = 1;");
                sqlite3_close(first);
                return wrote && intoTheLog("UPDATE Track SET title = 'landed' WHERE id = 1;") ? ChangeOutcome::success()
                                                                                              : ChangeOutcome::failure("m.db not written");
            }),
            std::make_shared<ScriptedChangeOfBoth>("skipped", pathToUtf8(stick.db), pathToUtf8(stick.pdb), pdbFirst, [&](SaveContext &) -> ChangeOutcome {
                check(intoTheLog("UPDATE Track SET title = 'skipped' WHERE id = 1;")
                          && infrastructure::writeFileDurablyAtomic(pathToUtf8(stick.pdb), "pdb after"),
                      what + ": the change that is skipped wrote both");
                other = std::make_unique<OtherProgram>(stick.pdb, stick.db, std::string(), fs::path(), OtherProgram::Has::Alone);
                throw infrastructure::engine::DamagedEngineRowError("damaged on purpose");
            }),
        });
        other.reset();
        const std::string wal = pathToUtf8(stick.db) + "-wal";
        check(result.error.isEmpty() && result.appliedIds.contains(QStringLiteral("landed")),
              what + ": the save landed without the one skipped: " + result.error.toStdString());
        check(read(stick.pdb) == pdbBefore, what + ": export.pdb went back");
        const QString said = result.error + result.warning;
        check(!said.contains(QStringLiteral("nother program")), what + ": nothing is said of another program: " + said.toStdString());
        check(!fs::exists(pathFromUtf8(wal + ".seabass-stale")) && fs::exists(pathFromUtf8(wal)), what + ": the log that went back stays");
        const std::string seen = seenByTheNextProgram(stick.db, "SELECT title || '/' || artist FROM Track WHERE id = 1;");
        check(seen == "landed/landed", what + ": the next program finds the change that landed: \"" + seen + "\"");
    }

    const QString maybeOlder = logStays(QStringLiteral("the Engine library")) + QLatin1Char(' ') + undoToBeSafe;

    // 3. The other program shares m.db through SQLite (#514 review, M1). Its
    //    write goes through the log beside it, or it only checkpoints, which
    //    plays Seabass's frames into m.db and leaves the log as it was: the
    //    same as a write in place, seen from outside. Either way the log is
    //    the two programs' to share, so it stays, nothing of either is lost,
    //    and where it may hold frames of ours over a database that changed,
    //    that is said. The stick's log does not claim that it is gone.
    for (const auto &[name, sql] : {std::pair<std::string, std::string>{"writes through the log",
                                                                         "UPDATE Track SET artist = 'theirs' WHERE id = 1;"},
                                    std::pair<std::string, std::string>{"only checkpoints", "PRAGMA wal_checkpoint(PASSIVE);"}}) {
        const std::string what = "WAL mode, another program that shares m.db " + name;
        const bool writes = name == "writes through the log";
        const Stick stick(writes ? "shares_writes" : "shares_checkpoints", "wal");
        const std::string dbBefore = read(stick.db);
        bool walHadOurs = false;
        bool acted = false;
        const SaveLoopResult result = saveWhileAnotherActs(stick, [&, sql = sql] {
            return std::make_unique<OtherProgram>(std::vector<fs::path>{stick.pdb}, [&, sql] {
                acted = throughSqlite(stick.db, sql);
                return acted;
            });
        }, &walHadOurs);
        const fs::path wal = pathFromUtf8(pathToUtf8(stick.db) + "-wal");
        check(result.error.isEmpty() && result.appliedIds.size() == 2, what + ": the save landed: " + result.error.toStdString());
        check(walHadOurs && acted, what + ": our write was in the log, and theirs went through");
        if (!writes) {
            check(read(stick.db) != dbBefore, what + ": their checkpoint wrote m.db");
        }
        check(result.warning.contains(QStringLiteral("Another program changed the Engine library during this save")),
              what + ": the save says so: " + result.warning.toStdString());
        check(!fs::exists(pathFromUtf8(pathToUtf8(wal) + ".seabass-stale")), what + ": no log is moved aside");
        check(fs::exists(wal) && fs::file_size(wal) > 0, what + ": the log stays where both programs share it");
        const std::string seen = seenByTheNextProgram(stick.db, "SELECT title || '/' || ifnull(artist, '') FROM Track WHERE id = 1;");
        check(seen == (writes ? "ours/theirs" : "ours/"),
              what + ": the next program finds the database whole, with what both wrote: \"" + seen + "\"");
        if (!writes) {
            check(result.warning.contains(maybeOlder), what + ": that the log stays beside it is said: " + result.warning.toStdString());
        }
        check(stickLog(stick.root).find("own log is not left beside it") == std::string::npos,
              what + ": the stick's log does not say the log is gone");
    }

    // 4. The hold that keeps the writers from checkpointing as they close
    //    does not hold (#514 review, S3): their write left m.db so that
    //    SQLite does not take it for a database. The save closes all the
    //    same, and says that the library may be damaged and what to do.
    //    Also within one time step, where only content tells (#543).
    for (const bool inOneStep : {false, true}) {
        const std::string what = std::string("WAL mode, m.db written so that it no longer opens as a database")
                                 + (inOneStep ? ", every file in one time step" : "");
        std::optional<testing::OneTimeStep> step;
        if (inOneStep) {
            step.emplace(1s);
        }
        const Stick stick(inOneStep ? "hold_fails_step" : "hold_fails", "wal");
        bool sameSize = false;
        const SaveLoopResult result = saveWhileAnotherActs(stick, [&] {
            return std::make_unique<OtherProgram>(std::vector<fs::path>{stick.pdb}, std::vector<fs::path>{stick.db}, [&] {
                const std::string before = read(stick.db);
                const std::string theirs = std::string(4096, '\x5a') + before.substr(4096);
                sameSize = theirs.size() == before.size();
                writeInPlace(stick.db, theirs);
                return true;
            });
        });
        check(sameSize, what + ": at the size m.db had");
        check(result.error.isEmpty() && result.appliedIds.size() == 2, what + ": the save landed: " + result.error.toStdString());
        check(result.warning.contains(QStringLiteral(
                  "Seabass may have written its own change log into the Engine library as it closed it, so the library "
                  "may be damaged.")),
              what + ": the save says the library may be damaged: " + result.warning.toStdString());
        check(result.warning.contains(undoToBeSafe) && warning514(result.warning).count(QStringLiteral("Undo Last Save")) == 1,
              what + ": and what to do, once: " + result.warning.toStdString());
        check(!warning514(result.warning).contains(QStringLiteral("Library Health")),
              what + ": not Library Health, which does not look for damage: " + result.warning.toStdString());
    }

    // 5. The import counter is not settled into a library another program
    //    changed during the save (#514 review, S2): their write put the
    //    counter back, so it no longer matches export.pdb, and the save says
    //    what that means instead of writing a row into their m.db.
    {
        const std::string what = "m.db with the import counter put back while the save waited";
        const Stick stick("import_level");
        std::string error;
        check(infrastructure::engine::markRekordboxLibraryImported(pathToUtf8(stick.engine), 15132, &error),
              what + ": the counter starts level with export.pdb: " + error);
        const fs::path copy = stick.db.parent_path() / "theirs.db";
        fs::copy_file(stick.db, copy);
        check(throughSqlite(copy, "UPDATE Information SET lastRekordBoxLibraryImportReadCounter = 14204;"),
              what + ": their copy has the old counter");
        const std::string theirs = read(copy);
        fs::remove(copy);
        const SaveLoopResult result = saveWhileAnotherActs(stick, [&] {
            return std::make_unique<OtherProgram>(stick.pdb, stick.db, theirs);
        }, nullptr, "UPDATE Track SET title = 'ours' WHERE id = (SELECT min(id) FROM Track);");
        check(result.error.isEmpty() && result.appliedIds.size() == 2, what + ": the save landed: " + result.error.toStdString());
        check(read(stick.db) == theirs, what + ": m.db is as the other program left it: counter "
                                             + ask(stick.db, "SELECT lastRekordBoxLibraryImportReadCounter FROM Information;"));
        check(result.warning.contains(QStringLiteral(
                  "Engine's record of the rekordbox import does not match export.pdb after this save, so a Denon player "
                  "may offer to import the rekordbox library over the Engine one. Library Health can mark it imported "
                  "(another program changed the Engine library during this save)")),
              what + ": and the save says what that means: " + result.warning.toStdString());
    }

    // 6. exportLibrary.db, written by the real OneLibrary writer, which
    //    folds its log at the end of the save (#514 review, M2). Another
    //    program writes the database in place while the save waits: the
    //    writer must not checkpoint into it, nor close so that SQLite does.
    {
        const std::string what = "exportLibrary.db written in place while the save waited";
        const Stick stick("onelibrary");
        const fs::path library = pathFromUtf8(testing::oneLibraryDbApart(pathToUtf8(stick.pioneer)));
        const fs::path wal = pathFromUtf8(pathToUtf8(library) + "-wal");
        const std::vector<std::int64_t> playlists = testing::oneLibraryPlaylistsApart(pathToUtf8(stick.pioneer));
        check(playlists.size() >= 2, what + ": the library has two playlists: " + std::to_string(playlists.size()));
        check(!fs::exists(wal) || fs::file_size(wal) == 0, what + ": and no log with anything in it");
        std::string theirs;
        if (playlists.size() >= 2) {
            const fs::path copy = library.parent_path() / "theirs.db";
            fs::copy_file(library, copy);
            const std::string renamed = testing::oneLibrarySqlApart(
                pathToUtf8(copy), "UPDATE playlist SET name = 'theirs' WHERE playlist_id = " + std::to_string(playlists[1]) + ";",
                false);
            check(renamed.empty(), what + ": their copy has their rename: " + renamed);
            theirs = read(copy);
            fs::remove(copy);
        }
        bool wroteOurs = false;
        bool walHadOurs = false;
        std::unique_ptr<OtherProgram> other;
        const SaveLoopResult result = stick.save({
            std::make_shared<ScriptedChange>("onelibrary", "onelibrary", pathToUtf8(library), [&](SaveContext &ctx) {
                wroteOurs = !playlists.empty()
                    && testing::renameOneLibraryPlaylistInSaveApart(ctx, pathToUtf8(stick.pioneer), playlists[0], "ours");
                walHadOurs = fs::exists(wal) && fs::file_size(wal) > 0;
                return wroteOurs ? ChangeOutcome::success() : ChangeOutcome::failure("exportLibrary.db not written");
            }),
            std::make_shared<ScriptedChange>("pdb", "rekordbox", pathToUtf8(stick.pdb), [&](SaveContext &) {
                other = std::make_unique<OtherProgram>(std::vector<fs::path>{stick.pdb}, [&] {
                    writeInPlace(library, theirs);
                    return true;
                });
                return infrastructure::writeFileDurablyAtomic(pathToUtf8(stick.pdb), read(stick.pdb))
                    ? ChangeOutcome::success()
                    : ChangeOutcome::failure("export.pdb not written");
            }),
        });
        const bool wrote = other && other->wrote();
        other.reset();
        check(result.error.isEmpty() && result.appliedIds.size() == 2, what + ": the save landed: " + result.error.toStdString());
        check(wroteOurs && walHadOurs && wrote, what + ": our rename went into its log, and they wrote the database");
        check(read(library) == theirs, what + ": exportLibrary.db is as the other program left it");
        check(!fs::exists(pathFromUtf8(pathToUtf8(wal) + ".seabass-stale")), what + ": no log is moved aside");
        check(fs::exists(wal) && fs::file_size(wal) > 0, what + ": our log stays beside it, not played in");
        check(result.warning.contains(QStringLiteral("Another program changed")),
              what + ": the save says so: " + result.warning.toStdString());
        check(result.warning.contains(QStringLiteral("A change log is still beside "))
                  && result.warning.contains(QStringLiteral(" and may no longer fit it. ") + undoToBeSafe),
              what + ": and that the log stays beside it: " + result.warning.toStdString());
        check(!result.warning.contains(QStringLiteral("write-ahead log")),
              what + ": not that the fold failed: " + result.warning.toStdString());
        {
            // Their database alone, as they wrote it, still reads whole.
            const fs::path copy = library.parent_path() / "check.db";
            fs::copy_file(library, copy);
            const std::string integrity = testing::oneLibrarySqlApart(pathToUtf8(copy), "PRAGMA integrity_check;", true);
            fs::remove(copy);
            check(integrity == "ok", what + ": their database reads whole: " + integrity);
        }
    }

    // 7. The hold waits for a lock a while rather than giving up at once
    //    (#514 review, S1).
    {
        const fs::path dir = testing::scratchRoot() / "seabass_changed_by_others_busy";
        fs::remove_all(dir);
        fs::create_directories(dir);
        const fs::path db = dir / "busy.db";
        sqlite3_close(open(db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE));
        check(ask(db, "PRAGMA journal_mode = wal;") == "wal", "busy: the database is in WAL mode");
        throughSqlite(db, "CREATE TABLE t(x); INSERT INTO t VALUES (1);");
        sqlite3 *other = open(db);
        // Read first, so it keeps the shared index and can let go again.
        const bool locked = sqlite3_exec(other,
                                         "SELECT count(*) FROM t; PRAGMA locking_mode = EXCLUSIVE; BEGIN EXCLUSIVE; "
                                         "INSERT INTO t VALUES (2); COMMIT;",
                                         nullptr, nullptr, nullptr) == SQLITE_OK;
        check(locked, "busy: another connection has the database to itself");
        std::thread lets([other] {
            std::this_thread::sleep_for(700ms);
            sqlite3_exec(other, "PRAGMA locking_mode = NORMAL; SELECT count(*) FROM t;", nullptr, nullptr, nullptr);
        });
        std::string error;
        {
            const infrastructure::SqliteHoldShared hold(pathToUtf8(db));
            error = hold.error();
        }
        lets.join();
        sqlite3_close(other);
        check(error.empty(), "busy: the hold waits for the other connection to let go: " + error);
        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    // 8. Cancel in the wait for export.pdb, after another program changed a
    //    library (#514 review round 2, M1): the save goes back, and the
    //    rollback closes the writers no differently from the end of a save
    //    that lands. Nothing of Seabass's log is played into their database.
    //    Also within one time step, where only content tells (#543).
    for (const bool inOneStep : {false, true}) {
        const std::string what = std::string("Cancel in the wait, WAL m.db written in place meanwhile") + (inOneStep ? ", every file in one time step" : "");
        std::optional<testing::OneTimeStep> step;
        if (inOneStep) {
            step.emplace(1s);
        }
        const Stick stick(std::string("cancel_in_place") + (inOneStep ? "_step" : ""), "wal");
        const std::string theirs = theirBytes(stick.db);
        check(theirs.size() == fs::file_size(stick.db), what + ": their m.db has the size it has now, so only its content tells");
        bool walHadOurs = false;
        bool acted = false;
        const SaveLoopResult result = saveWithAWait(stick, ourEngineWrite(stick, &walHadOurs), [&] {
            return std::make_unique<OtherProgram>(stick.pdb, stick.db, theirs);
        }, true, &acted);
        const fs::path wal = pathFromUtf8(pathToUtf8(stick.db) + "-wal");
        std::cout << "info  " << what << ": " << result.error.toStdString() << "\n";
        check(!result.error.isEmpty() && result.appliedIds.isEmpty(), what + ": the save went back");
        check(walHadOurs && acted, what + ": our write was in m.db-wal, and they wrote m.db");
        check(read(stick.pdb) == "pdb before", what + ": export.pdb is not written");
        check(read(stick.db) == theirs, what + ": m.db is as the other program left it, nothing of ours played into it");
        const bool logBeside = fs::exists(wal) && fs::file_size(wal) > 0;
        check(!logBeside || result.error.contains(logStays(QStringLiteral("the Engine library"))),
              what + ": a log of ours left beside it is said: " + result.error.toStdString());
        if (!logBeside) {
            check(seenByTheNextProgram(stick.db, Title) == "theirs", what + ": the next program finds their write");
        }
        check(!result.error.contains(QStringLiteral("damaged")), what + ": the library is not called damaged");
    }
    for (const bool inOneStep : {false, true}) {
        // The same where the wait is in a finish hook, as a commit of
        // export.pdb from its scratch copy is (#514 review round 3, S1): the
        // hook fails, no change went back, and rollBackSave() is the first
        // to close Seabass's connection.
        const std::string what = std::string("Cancel in a finish hook's wait, WAL m.db written in place meanwhile") + (inOneStep ? ", every file in one time step" : "");
        std::optional<testing::OneTimeStep> step;
        if (inOneStep) {
            step.emplace(1s);
        }
        const Stick stick(std::string("cancel_in_hook") + (inOneStep ? "_step" : ""), "wal");
        const std::string theirs = theirBytes(stick.db);
        check(theirs.size() == fs::file_size(stick.db), what + ": their m.db has the size it has now, so only its content tells");
        bool walHadOurs = false;
        std::unique_ptr<OtherProgram> running;
        const SaveLoopResult result = stick.save({
            ourEngineWrite(stick, &walHadOurs),
            std::make_shared<ScriptedChange>("pdb", "rekordbox", pathToUtf8(stick.pdb), [&](SaveContext &ctx) {
                ctx.onFinish([&](bool) {
                    running = std::make_unique<OtherProgram>(stick.pdb, stick.db, theirs);
                    const infrastructure::WaitForOpenFiles cancelled([&](const std::string &) { return !running->wrote(); },
                                                                     [] {});
                    if (!infrastructure::writeFileDurablyAtomic(pathToUtf8(stick.pdb), "pdb after")) {
                        throw std::runtime_error("export.pdb not written: the wait for it was cancelled");
                    }
                });
                return ChangeOutcome::success();
            }),
        });
        const bool acted = running && running->wrote();
        running.reset();
        const fs::path wal = pathFromUtf8(pathToUtf8(stick.db) + "-wal");
        std::cout << "info  " << what << ": " << result.error.toStdString() << "\n";
        check(!result.error.isEmpty() && result.appliedIds.isEmpty(), what + ": the save went back");
        check(walHadOurs && acted, what + ": our write was in m.db-wal, and they wrote m.db");
        check(read(stick.pdb) == "pdb before", what + ": export.pdb is not written");
        check(read(stick.db) == theirs, what + ": m.db is as the other program left it, nothing of ours played into it");
        const bool logBeside = fs::exists(wal) && fs::file_size(wal) > 0;
        check(!logBeside || result.error.contains(logStays(QStringLiteral("the Engine library"))),
              what + ": a log of ours left beside it is said: " + result.error.toStdString());
        check(!result.error.contains(QStringLiteral("damaged")), what + ": the library is not called damaged");
    }
    {
        const std::string what = "Cancel in the wait, WAL m.db written by a second connection meanwhile";
        const Stick stick("cancel_shares", "wal");
        bool walHadOurs = false;
        bool acted = false;
        std::string theirDb;
        const SaveLoopResult result = saveWithAWait(stick, ourEngineWrite(stick, &walHadOurs), [&] {
            return std::make_unique<OtherProgram>(std::vector<fs::path>{stick.pdb}, [&] {
                const bool done = throughSqlite(stick.db, "UPDATE Track SET artist = 'theirs' WHERE id = 1;");
                theirDb = read(stick.db);
                return done;
            });
        }, true, &acted);
        const fs::path wal = pathFromUtf8(pathToUtf8(stick.db) + "-wal");
        std::cout << "info  " << what << ": " << result.error.toStdString() << "\n";
        check(!result.error.isEmpty() && result.appliedIds.isEmpty(), what + ": the save went back");
        check(walHadOurs && acted, what + ": our write was in m.db-wal, and theirs went through it");
        check(read(stick.db) == theirDb, what + ": no connection of ours checkpointed into m.db as it closed");
        check(fs::exists(wal) && fs::file_size(wal) > 0 && !fs::exists(pathFromUtf8(pathToUtf8(wal) + ".seabass-stale")),
              what + ": the log both share stays where it is");
        check(result.error.contains(logStays(QStringLiteral("the Engine library"))),
              what + ": and that it stays is said: " + result.error.toStdString());
        const std::string seen = seenByTheNextProgram(stick.db, "SELECT ifnull(artist, '') FROM Track WHERE id = 1;");
        check(seen == "theirs", what + ": the next program finds the database whole, with their write: \"" + seen + "\"");
    }
    {
        const std::string what = "Cancel in the wait, exportLibrary.db written in place meanwhile";
        const Stick stick("cancel_onelibrary");
        const fs::path library = pathFromUtf8(testing::oneLibraryDbApart(pathToUtf8(stick.pioneer)));
        const fs::path wal = pathFromUtf8(pathToUtf8(library) + "-wal");
        const std::vector<std::int64_t> playlists = testing::oneLibraryPlaylistsApart(pathToUtf8(stick.pioneer));
        std::string theirs;
        if (playlists.size() >= 2) {
            const fs::path copy = library.parent_path() / "theirs.db";
            fs::copy_file(library, copy);
            check(testing::oneLibrarySqlApart(pathToUtf8(copy),
                                              "UPDATE playlist SET name = 'theirs' WHERE playlist_id = "
                                                  + std::to_string(playlists[1]) + ";",
                                              false)
                      .empty(),
                  what + ": their copy has their rename");
            theirs = read(copy);
            fs::remove(copy);
        }
        bool walHadOurs = false;
        bool acted = false;
        const auto ours = std::make_shared<ScriptedChange>("onelibrary", "onelibrary", pathToUtf8(library), [&](SaveContext &ctx) {
            const bool wrote = playlists.size() >= 2
                && testing::renameOneLibraryPlaylistInSaveApart(ctx, pathToUtf8(stick.pioneer), playlists[0], "ours");
            walHadOurs = fs::exists(wal) && fs::file_size(wal) > 0;
            return wrote ? ChangeOutcome::success() : ChangeOutcome::failure("exportLibrary.db not written");
        });
        const SaveLoopResult result = saveWithAWait(stick, ours, [&] {
            return std::make_unique<OtherProgram>(std::vector<fs::path>{stick.pdb}, [&] {
                writeInPlace(library, theirs);
                return true;
            });
        }, true, &acted);
        std::cout << "info  " << what << ": " << result.error.toStdString() << "\n";
        check(!result.error.isEmpty() && result.appliedIds.isEmpty(), what + ": the save went back");
        check(walHadOurs && acted, what + ": our rename was in its log, and they wrote the database");
        check(read(library) == theirs, what + ": exportLibrary.db is as the other program left it, nothing of ours played into it");
        check(fs::exists(wal) && fs::file_size(wal) > 0, what + ": our log stays beside it");
        check(result.error.contains(QStringLiteral("A change log is still beside "))
                  && result.error.contains(QStringLiteral(" and may no longer fit it.")),
              what + ": and that is said: " + result.error.toStdString());
        check(!result.error.contains(QStringLiteral("damaged")), what + ": the library is not called damaged");
    }

    // 9. A change that declares exportLibrary.db and writes nothing there, so
    //    no writer of Seabass's is made on it; rekordbox writes it through its
    //    own log in the wait (#514 review round 2, M2). Nothing of Seabass's
    //    was near it: it is not called damaged.
    {
        const std::string what = "exportLibrary.db declared, not written, and written by rekordbox in the wait";
        const Stick stick("declared_only");
        const fs::path library = pathFromUtf8(testing::oneLibraryDbApart(pathToUtf8(stick.pioneer)));
        const fs::path wal = pathFromUtf8(pathToUtf8(library) + "-wal");
        const std::vector<std::int64_t> playlists = testing::oneLibraryPlaylistsApart(pathToUtf8(stick.pioneer));
        bool acted = false;
        std::string theirWrite = "no playlist";
        const SaveLoopResult result = saveWithAWait(
            stick,
            std::make_shared<ScriptedChange>("onelibrary", "onelibrary", pathToUtf8(library),
                                             [](SaveContext &) { return ChangeOutcome::success(); }),
            [&] {
                return std::make_unique<OtherProgram>(std::vector<fs::path>{stick.pdb}, [&] {
                    theirWrite = playlists.empty() ? theirWrite
                                                   : testing::oneLibraryWriteLeavingLogApart(
                                                         pathToUtf8(library), "UPDATE playlist SET name = 'theirs' WHERE playlist_id = "
                                                                                  + std::to_string(playlists[0]) + ";");
                    return theirWrite.empty();
                });
            },
            false, &acted);
        check(result.error.isEmpty() && result.appliedIds.size() == 2, what + ": the save landed: " + result.error.toStdString());
        check(acted && fs::exists(wal) && fs::file_size(wal) > 0, what + ": their write is in the log beside it: " + theirWrite);
        check(result.warning.contains(QStringLiteral("Another program changed")), what + ": the save says so: " + result.warning.toStdString());
        check(!result.warning.contains(QStringLiteral("damaged")) && !result.warning.contains(QStringLiteral("own change log")),
              what + ": and does not call it damaged: " + result.warning.toStdString());
    }

    // 10. rekordbox writes exportLibrary.db through the log Seabass's writer
    //     wrote too (#514 review round 2, S1): the log stays, as both
    //     programs' rows are in it, and a player does not read it, so the
    //     person is told to open the stick once in rekordbox.
    {
        const std::string what = "exportLibrary.db written by Seabass and by rekordbox through one log";
        const Stick stick("shared_onelibrary_log");
        const fs::path library = pathFromUtf8(testing::oneLibraryDbApart(pathToUtf8(stick.pioneer)));
        const fs::path wal = pathFromUtf8(pathToUtf8(library) + "-wal");
        const std::vector<std::int64_t> playlists = testing::oneLibraryPlaylistsApart(pathToUtf8(stick.pioneer));
        const std::string dbBefore = read(library);
        bool acted = false;
        std::string theirWrite = "no playlists";
        const auto ours = std::make_shared<ScriptedChange>("onelibrary", "onelibrary", pathToUtf8(library), [&](SaveContext &ctx) {
            return playlists.size() >= 2
                    && testing::renameOneLibraryPlaylistInSaveApart(ctx, pathToUtf8(stick.pioneer), playlists[0], "ours")
                ? ChangeOutcome::success()
                : ChangeOutcome::failure("exportLibrary.db not written");
        });
        const SaveLoopResult result = saveWithAWait(stick, ours, [&] {
            return std::make_unique<OtherProgram>(std::vector<fs::path>{stick.pdb}, [&] {
                theirWrite = playlists.size() < 2 ? theirWrite
                                                  : testing::oneLibraryWriteLeavingLogApart(
                                                        pathToUtf8(library), "PRAGMA busy_timeout = 2000; UPDATE playlist SET name = 'theirs' "
                                                                             "WHERE playlist_id = " + std::to_string(playlists[1]) + ";");
                return theirWrite.empty();
            });
        }, false, &acted);
        check(result.error.isEmpty() && result.appliedIds.size() == 2, what + ": the save landed: " + result.error.toStdString());
        check(acted, what + ": rekordbox wrote through the log: " + theirWrite);
        check(read(library) == dbBefore && fs::exists(wal) && fs::file_size(wal) > 0,
              what + ": nothing is folded into the database, the log stays");
        const std::string seen = playlists.size() < 2 ? std::string()
                                                       : oneLibrarySeenNext(library, "SELECT group_concat(name, '/') FROM (SELECT name FROM "
                                                                                     "playlist WHERE playlist_id IN ("
                                                                                         + std::to_string(playlists[0]) + ", "
                                                                                         + std::to_string(playlists[1])
                                                                                         + ") ORDER BY playlist_id);");
        check(seen == "ours/theirs" || seen == "theirs/ours", what + ": the next program finds both renames: \"" + seen + "\"");
        check(result.warning.contains(QStringLiteral(" holds what both programs wrote, and a player does not read it. Open "
                                                     "the stick once in rekordbox before you play from it.")),
              what + ": the save says to open it in rekordbox first: " + result.warning.toStdString());
        check(!result.warning.contains(QStringLiteral("damaged")), what + ": not that it is damaged");
        check(result.warning.indexOf(QStringLiteral("Open the stick once in rekordbox"))
                  < result.warning.indexOf(QStringLiteral("Close rekordbox and Engine DJ")),
              what + ": first open the stick in rekordbox, then close it: " + result.warning.toStdString());
    }

    // 10. A program that opens m.db only after Seabass's first look, shares
    //     it, and still has it as the wait ends (#543). Seabass can't tell
    //     what m.db held: at the first look its time counted, so nothing was
    //     read. Where it wrote m.db in place at the same size, its first
    //     bytes and its time the same (as on FAT while it keeps the file
    //     open), m.db is not as the save's own copy from before its first
    //     write: it is held as the writers close, so that closing them plays
    //     nothing of Seabass's log into it, the log stays beside it, and the
    //     stick's log says so; nothing tells the person, as nobody is known
    //     to have written it. Where it only had it open, m.db is as before
    //     the save and the log is folded in as ever. With Cancel the save
    //     goes back, and m.db, still open in that program, is not put back.
    //     "breaks": its write leaves m.db so that the hold can't open it.
    //     That is logged, and with Cancel nothing calls m.db damaged
    //     either: nobody is known to have written it.
    for (const auto &[how, cancel] : {std::pair{"writes", false}, std::pair{"open", false}, std::pair{"writes", true},
                                      std::pair{"breaks", true}}) {
        const bool writes = std::string(how) != "open";
        const bool breaks = std::string(how) == "breaks";
        const std::string what = std::string("WAL m.db ")
                                 + (breaks ? "written in place so that it no longer opens" : writes ? "written in place" : "only open")
                                 + " by a program that opened it after the first look" + (cancel ? ", then Cancel" : "");
        const Stick stick(std::string("held_after_first_look_") + how + (cancel ? "_cancel" : ""), "wal");
        std::string theirs;
        bool keptHeadAndSize = false;
        const auto other = [&] {
            return std::make_unique<OtherProgram>(std::vector<fs::path>{stick.pdb}, std::vector<fs::path>{stick.db}, [&] {
                if (!writes) {
                    return true;
                }
                const std::string before = read(stick.db);
                theirs = before;
                if (breaks) {
                    theirs.replace(100, 3996, std::string(3996, '\x5a'));
                }
                for (std::size_t at = theirs.find("before", 100); at != std::string::npos; at = theirs.find("before", at)) {
                    theirs.replace(at, 6, "theirs");
                }
                keptHeadAndSize = theirs != before && theirs.size() == before.size() && theirs.compare(0, 100, before, 0, 100) == 0;
                const auto time = infrastructure::lastWriteTime(stick.db);
                writeInPlace(stick.db, theirs);
                infrastructure::setLastWriteTime(stick.db, time);
                return true;
            }, true);
        };
        bool walHadOurs = false;
        bool acted = false;
        const SaveLoopResult result = cancel ? saveWithAWait(stick, ourEngineWrite(stick, &walHadOurs), other, true, &acted)
                                             : saveWhileAnotherActs(stick, other, &walHadOurs);
        const fs::path wal = pathFromUtf8(pathToUtf8(stick.db) + "-wal");
        const bool logBeside = fs::exists(wal) && fs::file_size(wal) > 0;
        const std::string saveLog = stickLog(stick.root);
        const bool heldSaid = saveLog.find("save: held m.db while the writers closed") != std::string::npos;
        std::cout << "info  " << what << ": " << result.error.toStdString() << " | " << result.warning.toStdString() << "\n";
        check(walHadOurs, what + ": our write was in m.db-wal");
        if (writes) {
            check(keptHeadAndSize, what + ": their write left m.db's size and first 100 bytes as they were");
        }
        check(!result.warning.contains(QStringLiteral("Another program")) && !result.error.contains(QStringLiteral("Another program"))
                  && !result.warning.contains(QStringLiteral("damaged")) && !result.error.contains(QStringLiteral("damaged")),
              what + ": nothing says another program wrote it, nor that it may be damaged");
        const bool notHeld = saveLog.find("save: could not hold m.db") != std::string::npos;
        check(breaks ? notHeld : !notHeld, what + (breaks ? ": the stick's log says the hold failed" : ": the hold held"));
        if (cancel) {
            check(!result.error.isEmpty() && result.appliedIds.isEmpty(), what + ": the save went back");
            check(breaks || heldSaid, what + ": the stick's log says m.db was held");
            // Still open in that program, m.db is not put back: their write
            // stays, and a log of ours beside it is said as what this save
            // may still have left there.
            check(read(stick.db) == theirs, what + ": m.db is as the other program left it");
            check(!logBeside
                      || result.error.contains(QStringLiteral(
                          "The Engine library may still hold what this save wrote")),
                  what + ": a log of ours left beside it is said: " + result.error.toStdString());
            continue;
        }
        check(result.error.isEmpty() && result.appliedIds.size() == 2, what + ": the save landed: " + result.error.toStdString());
        if (writes) {
            check(read(stick.db) == theirs, what + ": m.db is as the other program left it, nothing of ours played into it");
            check(logBeside && !fs::exists(pathFromUtf8(pathToUtf8(wal) + ".seabass-stale")),
                  what + ": the log of the save stays beside it, for the program that shares m.db to play in");
            check(heldSaid, what + ": and the stick's log says why");
        } else {
            check(!logBeside, what + ": the log of the save is folded into m.db as ever");
            check(seenByTheNextProgram(stick.db, Title) == "ours", what + ": which has the save's write");
            check(!heldSaid, what + ": and nothing was held");
        }
    }

    // 11. #514's question, then #527's (review of #527, N2). The save writes
    //     m.db, which another program writes too while the save waits, and
    //     imports a song, which is then damaged in its middle: its ends and
    //     its time, all the first check reads of it, are as the save left
    //     them. Undo Last Save asks about the library the other program
    //     changed alone; after that yes the copy aside finds the damaged song,
    //     and the second question names both; after that yes it is undone.
    //     Two questions at most: a third would mean the yes to the second did
    //     not cover what it named.
    {
        const std::string what = "#514's question, then #527's";
        const Stick stick("asked_twice", "delete");
        const std::string theirs = theirBytes(stick.db);
        const fs::path song = stick.root / "Contents" / "new.mp3";
        const std::string songBytes(3 * infrastructure::UndoEndsBytes, 's');
        bool walHadOurs = false;
        std::unique_ptr<OtherProgram> other;
        const SaveLoopResult result = stick.save({
            ourEngineWrite(stick, &walHadOurs),
            std::make_shared<ScriptedChange>("song", "engine", pathToUtf8(song), [&](SaveContext &) {
                fs::create_directories(song.parent_path());
                return infrastructure::writeFileDurablyAtomic(pathToUtf8(song), songBytes)
                    ? ChangeOutcome::success()
                    : ChangeOutcome::failure("the song not written");
            }),
            std::make_shared<ScriptedChange>("pdb", "rekordbox", pathToUtf8(stick.pdb), [&](SaveContext &) {
                other = std::make_unique<OtherProgram>(stick.pdb, stick.db, theirs);
                return infrastructure::writeFileDurablyAtomic(pathToUtf8(stick.pdb), "pdb after")
                    ? ChangeOutcome::success()
                    : ChangeOutcome::failure("export.pdb not written");
            }),
        });
        const bool wrote = other && other->wrote();
        other.reset();
        check(result.error.isEmpty() && result.appliedIds.size() == 3, what + ": the save landed: " + result.error.toStdString());
        check(wrote && read(stick.db) == theirs, what + ": the other program wrote m.db in the wait");
        check(read(song) == songBytes, what + ": the song imported");
        const UndoFingerprints kept = keptForUndo(result);
        const std::string dbKey = application::normalizedPathKey(pathToUtf8(stick.db));
        const std::string songKey = application::normalizedPathKey(pathToUtf8(song));
        check(kept.contains(songKey) && kept.at(songKey).kind == infrastructure::UndoFingerprintKind::Ends
                  && infrastructure::compareUndoFingerprintWithFile(kept.at(songKey), song)
                         == infrastructure::UndoFingerprintVerdict::Same,
              what + ": the song is known by its ends");
        // Its ends read; between them it does not.
        const testing::ReadStops stops(song, 3 * infrastructure::UndoEndsBytes / 2);
        const auto untouched = [&] {
            return read(stick.db) == theirs && read(song) == songBytes && read(stick.pdb) == "pdb after";
        };
        int questions = 0;
        const SaveLoopResult first = stick.save({std::make_shared<RestoreBackupsChange>(result.backups, kept)});
        questions += first.undoAsk.empty() ? 0 : 1;
        check(first.undoAsk.size() == 1 && first.undoAsk.contains(dbKey)
                  && first.error.startsWith(QStringLiteral("The Engine library was changed after that save"))
                  && !first.error.contains(QStringLiteral("new.mp3")),
              what + ": first #514's question, of m.db alone: " + first.error.toStdString());
        check(untouched(), what + ": nothing written before the first yes");
        auto second = std::make_shared<RestoreBackupsChange>(result.backups, kept);
        second->allowOver(first.undoAsk);
        const SaveLoopResult secondResult = stick.save({second});
        questions += secondResult.undoAsk.empty() ? 0 : 1;
        std::string askedKeys;
        for (const auto &[key, file] : secondResult.undoAsk) {
            askedKeys += key + (file.damaged ? " (damaged)" : "") + "; ";
        }
        check(secondResult.undoAsk.size() == 2 && secondResult.undoAsk.contains(dbKey) && secondResult.undoAsk.contains(songKey)
                  && secondResult.undoAsk.at(songKey).damaged,
              what + ": after that yes, #527's question covers both: " + askedKeys);
        check(secondResult.error.contains(QStringLiteral("the file Contents/new.mp3"))
                  && secondResult.error.contains(QStringLiteral("or remove it if that save added it"))
                  && secondResult.error.contains(QStringLiteral("\n\nThe Engine library was changed after that save")),
              what + ": and names both, the damaged song and the library changed: " + secondResult.error.toStdString());
        std::cout << "info  " << what << ", the second question: " << secondResult.error.toStdString() << "\n";
        check(untouched(), what + ": nothing written before the second yes");
        auto third = std::make_shared<RestoreBackupsChange>(result.backups, kept);
        third->allowOver(secondResult.undoAsk);
        const SaveLoopResult undone = stick.save({third});
        questions += undone.undoAsk.empty() ? 0 : 1;
        check(undone.error.isEmpty() && undone.undoAsk.empty(),
              what + ": after the second yes, undone: " + undone.error.toStdString());
        check(questions == 2, what + ": two questions in all (" + std::to_string(questions) + ")");
        check(ask(stick.db, Title) == "before" && !fs::exists(song) && read(stick.pdb) == "pdb before",
              what + ": m.db and export.pdb as before the save, the song removed");
    }

    // The stick's last flush comes after everything the save writes to it:
    // what its connections write as they close, and its log's last line, the
    // one on what Undo Last Save noted (#523).
    {
        const std::string what = "flushed last";
        const Stick stick("flushed_last", "wal");
        const std::string stickRoot = pathToGenericUtf8(stick.root);
        const fs::path wal = pathFromUtf8(pathToUtf8(stick.db) + "-wal");
        int flushes = 0;
        std::string logAtFlush;
        bool walAtFlush = false;
        infrastructure::setFilesystemFlushForTests([&](const std::string &path, std::error_code &) {
            if (path.starts_with(stickRoot)) {
                ++flushes;
                logAtFlush = stickLog(stick.root);
                walAtFlush = fs::exists(wal) && fs::file_size(wal) > 0;
            }
            return infrastructure::FilesystemFlush::Done;
        });
        bool walHadOurs = false;
        const SaveLoopResult result = stick.save({ourEngineWrite(stick, &walHadOurs)});
        infrastructure::setFilesystemFlushForTests({});
        check(result.error.isEmpty() && walHadOurs, what + ": the save landed through its own connection: "
                                                        + result.error.toStdString());
        check(flushes > 0, what + ": the stick was flushed");
        const std::string log = stickLog(stick.root);
        check(log.find("file(s) fingerprinted") != std::string::npos, what + ": the log has the save's last line");
        check(logAtFlush == log, what + ": nothing went into the log after the last flush: \""
                                     + log.substr(std::min(logAtFlush.size(), log.size())) + "\"");
        check(flushes > 0 && !walAtFlush, what + ": the save's connection was closed, and its log played in, before the last flush");
    }

    std::cout << (failures == 0 ? "all passed" : std::to_string(failures) + " FAILED") << "\n";
    return failures == 0 ? 0 : 1;
}
