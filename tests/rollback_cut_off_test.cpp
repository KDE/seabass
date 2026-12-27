// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The rollback of a failed save, cut off after every single file step (#418).
//
// SQLite never checks that a -wal or a hot -journal belongs to the database
// beside it. A stick pulled while a rollback has put one of the two back and
// not the other holds two moments of the library, and the next program that
// opens it (a player) makes a mix of them. So each case here copies the
// database and its logs as they are at every step of the rollback, opens
// each copy as a player would, and asks for two things: SQLite's
// integrity_check, and that the rows are those of one moment, before the
// save or after one of its changes. Every cut is printed with the state it
// holds.
//
// The databases are made with SQLCipher, encrypted as exportLibrary.db is,
// and without a key, which makes a plain SQLite file of it. A log that no
// connection could fold (Seabass or the stick gone in the middle) is made by
// putting the files back as they were while the connection was still open.
//
// - case 1: two changes in a -wal, the second fails: rollBackChange() puts
//   back a database and the older log that goes with it. Encrypted, plain.
// - case 2: the same with the newer log still on the stick.
// - case 3: a log from before the save, and a commit at its end that fails:
//   rollBackSave() alone.
// - case 4: m.db with a hot -journal the failed change left.
// - case 5: SQLite refuses to settle the log.
// - case 6: another program reads the database during the rollback, so the
//   log is settled in a copy. The reader is a process of its own, as a
//   player is: two copies of SQLite in one process do not see each other's
//   locks.
// - case 7: SQLite refuses, and the stick is full.
// - case 8: the stick is pulled at each step, comes back, and the save's
//   backup is restored.
// - case 9: what the rollback puts back is not noted as Seabass's own.
// - case 11: another program changes the database once the content to put
//   back is written beside it: what it wrote stays, and is whole. With the
//   log set aside, and with a reader and the log settled in a copy. And
//   where the log was settled, or there was none, for the rollback and for
//   the restore of the save's backup, which Undo Last Save does. Each also
//   with every write in one two-second step of the stick, whose times are up
//   to 2 s ahead of the clock, or an hour (#492).
// - case 10: a database whose guard compares its bytes is not settled.
// - case 12: the log can no longer be looked at once the content to put back
//   is written beside it: no other program is blamed for that.
// - case 13: the database itself cannot be looked at, its newer log beside
//   it: it goes back without that log ever lying beside it.
// - case 14: the database can no longer be looked at once the content to put
//   back is written beside it, nor replaced: it keeps its own log, byte for
//   byte, and does not get the older one.
// - case 15: the database's time may hide a write, and at the last look it
//   cannot be read: nothing is put over it, and that is said. With a time
//   that hides nothing, not a byte of it is read for that look.
//
// Windows runs all but those with another program reading (case 6 and half
// of case 11), where it refuses to replace the open database at any step, and
// those with a file that cannot be looked at (a link loop, a privilege there).

#include <QString>
#include <QStringList>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <tuple>
#include <vector>

#include "application/path_key.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/undo_fingerprint.hpp"
#include "infrastructure/whole_file.hpp"
#include "hang_limit.hpp"
#include "one_time_step.hpp"
#include "pulled_stick.hpp"
#include "scratch_path.hpp"
#include "unlookable.hpp"

using namespace seabass;
using namespace seabass::gui;
using namespace seabass::infrastructure::onelibrary;
using seabass::application::CancellationToken;
using seabass::infrastructure::backup::FilesystemBackupStore;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cerr << "FAILED: " << what << "\n";
    }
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

fs::path beside(const fs::path &file, const std::string &suffix)
{
    fs::path out = file;
    out += suffix;
    return out;
}

// A connection a save holds open across its changes.
struct Connection
{
    Connection(const fs::path &file, bool encrypted, bool readOnly = false) : db(lib, pathToUtf8(file), readOnly)
    {
        if (encrypted) {
            db.exec(oneLibraryKeyPragma(pathToUtf8(file)));
        }
        if (!readOnly) {
            db.exec("PRAGMA wal_autocheckpoint=0;");
        }
    }
    SqlCipherLibrary lib;
    SqlCipherDb db;
};

// Rows and an index over them. Each change stays in its own corner of both,
// and the second frees pages the first one's log knows nothing of: the first
// one's log over the second one's database is then a mix that shows. (Where
// every change touches every page, an older log hides the newer database.)
const std::string Rows = "printf('%08x', (i*2654435761) % 4294967296) || hex(zeroblob(30)) FROM n;";
const std::string Before = "CREATE TABLE t(id INTEGER PRIMARY KEY, tag TEXT, pad TEXT);"
                           "CREATE INDEX t_tag ON t(tag, pad);"
                           "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<600) "
                           "INSERT INTO t SELECT i, 'before', "
                           + Rows;
const std::string One = "BEGIN; UPDATE t SET tag='one' WHERE id<30;"
                        "WITH RECURSIVE n(i) AS (SELECT 1001 UNION ALL SELECT i+1 FROM n WHERE i<1060) "
                        "INSERT INTO t SELECT i, 'one', "
                        + Rows + "COMMIT;";
// The second change in two commits, so that the first of them can be in the
// database already and the second still in the log.
const std::string TwoFirstBody = "DELETE FROM t WHERE id BETWEEN 200 AND 450; UPDATE t SET tag='two' WHERE id>1030;";
const std::string TwoSecondBody = "WITH RECURSIVE n(i) AS (SELECT 2001 UNION ALL SELECT i+1 FROM n WHERE i<2900) "
                                  "INSERT INTO t SELECT i, 'two', "
                                  + Rows;
const std::string TwoFirst = "BEGIN; " + TwoFirstBody + " COMMIT;";
const std::string TwoSecond = "BEGIN; " + TwoSecondBody + " COMMIT;";
const std::string Two = TwoFirst + TwoSecond;

// What a player that opens the database finds: its rows, or what is wrong.
struct Found
{
    std::string rows;
    std::string problem;
};

Found openedByAPlayer(const fs::path &file, bool encrypted)
{
    Found found;
    try {
        Connection connection(file, encrypted);
        SqlCipherStatement check(connection.db, "PRAGMA integrity_check(1)");
        const std::string answer = check.step() ? check.columnText(0) : std::string("no answer");
        if (answer != "ok") {
            found.problem = answer;
            return found;
        }
        SqlCipherStatement rows(connection.db, "SELECT tag, count(*), sum(id), sum(length(pad)) FROM t NOT INDEXED "
                                               "GROUP BY tag ORDER BY tag");
        while (rows.step()) {
            found.rows += rows.columnText(0) + ":" + std::to_string(rows.columnInt64(1)) + ":"
                          + std::to_string(rows.columnInt64(2)) + ":" + std::to_string(rows.columnInt64(3)) + " ";
        }
    } catch (const std::exception &e) {
        found.problem = e.what();
    }
    return found;
}

std::string ownProgram;

#if !defined(_WIN32)
// Another program in the middle of reading the database, until it goes.
class Reader
{
public:
    Reader(const fs::path &db, bool encrypted) : m_stop(testing::scratchRoot() / "rollback_cut_off_test" / "reader-stops")
    {
        fs::remove(m_stop);
        m_pipe = popen(("'" + ownProgram + "' --read '" + pathToUtf8(db) + "' " + (encrypted ? "encrypted" : "plain") + " '"
                        + pathToUtf8(m_stop) + "'")
                           .c_str(),
                       "r");
        char said[16] = {};
        reads = m_pipe && std::fgets(said, sizeof said, m_pipe) && std::strcmp(said, "reading\n") == 0;
    }
    ~Reader()
    {
        write(m_stop, "");
        if (m_pipe) {
            pclose(m_pipe);
        }
        std::error_code ec;
        fs::remove(m_stop, ec);
    }
    Reader(const Reader &) = delete;
    Reader &operator=(const Reader &) = delete;

    bool reads = false;

private:
    fs::path m_stop;
    std::FILE *m_pipe = nullptr;
};

int readUntilStopped(const fs::path &db, bool encrypted, const fs::path &stop)
{
    Connection connection(db, encrypted, true);
    SqlCipherStatement rows(connection.db, "SELECT id FROM t");
    if (!rows.step()) {
        return 1;
    }
    std::cout << "reading" << std::endl;
    tests::holdUntil("the program that reads the database", [&] { return fs::exists(stop); });
    return 0;
}
#endif

using Files = std::map<std::string, std::string>;  // name -> bytes

// The database and everything beside it that carries its name. Not the
// -shm: it is of no use to a program that opens the files anew.
Files filesOf(const fs::path &database)
{
    Files files;
    std::error_code ec;
    const std::string name = pathToUtf8(database.filename());
    for (fs::directory_iterator it(database.parent_path(), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string other = pathToUtf8(it->path().filename());
        if (other.starts_with(name) && !other.ends_with("-shm") && it->is_regular_file(ec)) {
            files[other] = read(it->path());
        }
    }
    return files;
}

void putFiles(const fs::path &folder, const Files &files)
{
    for (const auto &[name, bytes] : files) {
        write(folder / pathFromUtf8(name), bytes);
    }
}

struct Library
{
    fs::path stick;
    fs::path catalog;  // PIONEER or Engine Library
    fs::path db;
    bool encrypted = false;
    std::map<std::string, std::string> states;  // rows -> what they are

    std::string nameOf(const Found &found) const
    {
        if (!found.problem.empty()) {
            return "DAMAGED (" + found.problem + ")";
        }
        const auto state = states.find(found.rows);
        return state == states.end() ? "A MIX (" + found.rows + ")" : state->second;
    }
};

// `pullable`: pullStick() can take it. It then has a folder of its own, which
// goes whole.
Library makeLibrary(const fs::path &stick, bool encrypted, bool engine = false, const std::string &journalMode = "WAL",
                    bool pullable = false)
{
    const std::string cleared = testing::removeWithSticks(pullable ? stick.parent_path() : stick);
    check(cleared.empty(), cleared);
    if (pullable) {
        const std::string why = testing::makePullable(stick);
        check(why.empty(), why);
    }
    Library library;
    library.stick = stick;
    library.encrypted = encrypted;
    library.catalog = engine ? stick / "Engine Library" : stick / "PIONEER";
    library.db = engine ? library.catalog / "Database2" / "m.db" : library.catalog / "rekordbox" / "exportLibrary.db";
    fs::create_directories(library.db.parent_path());
    // The same steps on a database of its own say how each state reads.
    const fs::path reference = beside(stick, "-reference") / "reference.db";
    fs::remove_all(reference.parent_path());
    fs::create_directories(reference.parent_path());
    for (const auto &[sql, name] : {std::pair{Before, "as before the save"}, std::pair{One, "after change 1"},
                                    std::pair{TwoFirst, "halfway change 2"}, std::pair{TwoSecond, "after change 2"}}) {
        {
            Connection connection(reference, encrypted);
            connection.db.exec(sql);
        }
        library.states[openedByAPlayer(reference, encrypted).rows] = name;
    }
    check(library.states.size() == 4, "the four states read differently");
    fs::remove_all(reference.parent_path());
    Connection connection(library.db, encrypted);
    connection.db.exec("PRAGMA journal_mode=" + journalMode + ";");
    connection.db.exec(Before);
    return library;
}

// Runs `sql` and leaves the files as they were with the connection still
// open: its log beside the database, which no close has folded.
void leaveAsKilled(const Library &library, const std::string &sql)
{
    Files files;
    {
        Connection connection(library.db, library.encrypted);
        connection.db.exec(sql);
        files = filesOf(library.db);
    }
    putFiles(library.db.parent_path(), files);
    std::error_code ec;
    fs::remove(beside(library.db, "-shm"), ec);
}

class ScriptedChange : public PendingChange
{
public:
    ScriptedChange(QString id, fs::path file, std::function<ChangeOutcome(SaveContext &)> run)
        : m_id(std::move(id)), m_file(std::move(file)), m_run(std::move(run))
    {
    }
    QString id() const override { return m_id; }
    QString description() const override { return "apply " + m_id; }
    QString unit() const override { return "tracks"; }
    QStringList formatsTouched() const override { return {}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override
    {
        const std::string db = pathToUtf8(m_file);
        return {{db, "cut-off-test"}, {db + "-wal", "cut-off-test", true}, {db + "-journal", "cut-off-test", true}};
    }
    ChangeOutcome apply(SaveContext &ctx) override { return m_run(ctx); }

private:
    QString m_id;
    fs::path m_file;
    std::function<ChangeOutcome(SaveContext &)> m_run;
};

// Looks at every step of a rollback: before each replace, removal and
// rename, around each settling, and at each flush of the folder after one.
// Two looks that find the same files are one.
class Cuts
{
public:
    explicit Cuts(const Library &library) : m_library(library)
    {
        infrastructure::fileIsOpenForTesting() = [this](const std::string &file) {
            step("before " + pathToUtf8(pathFromUtf8(file).filename()));
            return false;
        };
        infrastructure::setDirectorySyncFailureForTests([this](const std::string &) {
            step("a rename done");
            return std::error_code();
        });
        settling(false);
    }
    ~Cuts()
    {
        infrastructure::fileIsOpenForTesting() = nullptr;
        infrastructure::setDirectorySyncFailureForTests({});
        FilesystemBackupStore::setSettleHooksForTesting({}, {}, false);
    }
    Cuts(const Cuts &) = delete;
    Cuts &operator=(const Cuts &) = delete;

    void settling(bool refused)
    {
        FilesystemBackupStore::setSettleHooksForTesting(
            [this](const std::string &) {
                ++settled;
                step("before the settling");
            },
            [this](const std::string &) { step("settled"); }, refused);
    }
    // From here on: the rollback.
    void watch()
    {
        m_watching = true;
        step("the change failed");
    }
    void step(const std::string &what)
    {
        if (!m_watching) {
            return;
        }
        if (onStep && onStep(m_steps++)) {
            m_watching = false;
            return;
        }
        Files now = filesOf(m_library.db);
        if (m_cuts.empty() || m_cuts.back().second != now) {
            m_cuts.emplace_back(what, std::move(now));
        }
    }
    void stop()
    {
        step("the end");
        m_watching = false;
    }

    // Opens every cut as a player would, says what it holds, and fails for
    // one that is not a single moment of the library. `mayBeAway`: the
    // database was away when the rollback began, so a cut may lack it.
    int judge(const std::string &what, bool mayBeAway = false)
    {
        int bad = 0;
        const fs::path folder = beside(m_library.stick, "-cut");
        const std::string name = pathToUtf8(m_library.db.filename());
        for (std::size_t i = 0; i < m_cuts.size(); ++i) {
            if (mayBeAway && !m_cuts[i].second.contains(name)) {
                std::cout << "  " << what << " cut " << i + 1 << " (" << m_cuts[i].first << "): no database\n";
                continue;
            }
            fs::remove_all(folder);
            putFiles(folder, m_cuts[i].second);
            std::string there;
            for (const auto &[file, bytes] : m_cuts[i].second) {
                there += (there.empty() ? "" : ", ") + file + " " + std::to_string(bytes.size());
            }
            const Found found = openedByAPlayer(folder / pathFromUtf8(name), m_library.encrypted);
            const std::string state = m_library.nameOf(found);
            const bool whole = found.problem.empty() && m_library.states.contains(found.rows);
            bad += whole ? 0 : 1;
            std::cout << "  " << what << " cut " << i + 1 << " (" << m_cuts[i].first << "): " << there << " -> " << state
                      << "\n";
            check(whole, what + ": cut " + std::to_string(i + 1) + " reads " + state);
        }
        fs::remove_all(folder);
        return bad;
    }
    std::size_t count() const { return m_cuts.size(); }

    // Asked at each step with its number: true ends the watching there.
    std::function<bool(int)> onStep;
    int settled = 0;

private:
    const Library &m_library;
    bool m_watching = false;
    int m_steps = 0;
    std::vector<std::pair<std::string, Files>> m_cuts;
};

struct Ran
{
    SaveLoopResult result;
    CutOffWrites noted;
};

// A save of `changes` on the library, through the save loop.
Ran save(const Library &library, const std::vector<std::shared_ptr<PendingChange>> &changes)
{
    const bool engine = library.db.filename() == "m.db";
    CancellationToken token;
    SaveContext ctx(token, application::NullProgressReporter::instance(), {},
                    engine ? QString() : pathToQString(library.catalog), engine ? pathToQString(library.catalog) : QString());
    if (library.encrypted) {
        ctx.noteWalDatabase(
            pathToUtf8(library.db), [](const std::string &db) { return OneLibraryCueWriter::foldLogOf(db); },
            [] { return true; });
    }
    Ran ran;
    ran.result = runSaveLoop(changes, ctx);
    ran.noted = ctx.cutOffWrites();
    return ran;
}

Connection &heldOpen(SaveContext &ctx, const Library &library)
{
    return ctx.shared<Connection>("cut-off-test", [&] { return std::make_unique<Connection>(library.db, library.encrypted); });
}

ChangeOutcome refused()
{
    return ChangeOutcome::failure("the second catalog refused");
}

std::shared_ptr<PendingChange> change(const char *id, const Library &library, std::function<ChangeOutcome(SaveContext &)> run)
{
    return std::make_shared<ScriptedChange>(QString::fromLatin1(id), library.db, std::move(run));
}

// The save of case 1: change 1 lands in the -wal of a connection the save
// keeps, change 2 lands there too and then fails.
std::vector<std::shared_ptr<PendingChange>> twoChanges(const Library &library, Cuts &cuts)
{
    return {change("one", library,
                   [&](SaveContext &ctx) {
                       heldOpen(ctx, library).db.exec(One);
                       return ChangeOutcome::success();
                   }),
            change("two", library, [&](SaveContext &ctx) {
                heldOpen(ctx, library).db.exec(Two);
                cuts.watch();
                return refused();
            })};
}

// The save of case 2: as case 1, with the newer log left on the stick beside
// a database that has the first half of its change already.
std::vector<std::shared_ptr<PendingChange>> twoChangesLeavingTheLog(const Library &library, Cuts &cuts,
                                                                    std::function<void()> asItFails = {})
{
    return {change("one", library,
                   [&](SaveContext &) {
                       leaveAsKilled(library, One);
                       return ChangeOutcome::success();
                   }),
            change("two", library, [&library, &cuts, asItFails](SaveContext &) {
                {
                    Connection connection(library.db, library.encrypted);
                    connection.db.exec(TwoFirst);
                }
                leaveAsKilled(library, TwoSecond);
                if (asItFails) {
                    asItFails();
                }
                cuts.watch();
                return refused();
            })};
}

std::string stateNow(const Library &library)
{
    return library.nameOf(openedByAPlayer(library.db, library.encrypted));
}

const std::string AsBefore = "as before the save";

std::string kind(bool encrypted)
{
    return encrypted ? "encrypted" : "plain";
}

}  // namespace

int main(int argc, char **argv)
{
#if !defined(_WIN32)
    if (argc == 5 && std::string(argv[1]) == "--read") {
        return readUntilStopped(pathFromUtf8(argv[2]), std::string(argv[3]) == "encrypted", pathFromUtf8(argv[4]));
    }
#endif
    ownProgram = argc > 0 ? argv[0] : "";
    const fs::path scratch = testing::scratchRoot() / "rollback_cut_off_test";
    const std::string cleared = testing::removeWithSticks(scratch);
    check(cleared.empty(), cleared);
    fs::create_directories(scratch);
    testing::sandboxSeabassHome(scratch / "home");

    for (const bool encrypted : {true, false}) {
        // 1. The older log goes back with its database.
        {
            const Library library = makeLibrary(scratch / ("one-" + kind(encrypted)), encrypted);
            Cuts cuts(library);
            const Ran ran = save(library, twoChanges(library, cuts));
            cuts.stop();
            check(ran.result.rolledBack, "case 1: rolled back: " + ran.result.error.toStdString());
            check(cuts.count() >= 3, "case 1: the rollback was seen in steps (" + std::to_string(cuts.count()) + ")");
            cuts.judge("case 1 " + kind(encrypted));
            check(stateNow(library) == AsBefore, "case 1 " + kind(encrypted) + ": ends " + stateNow(library));
            // 9. Whoever's bytes went back, they are not Seabass's own.
            check(!ran.noted.wholes.contains(application::normalizedPathKey(pathToUtf8(library.db)))
                      && !ran.noted.landed.contains(application::normalizedPathKey(pathToUtf8(library.db))),
                  "case 9 " + kind(encrypted) + ": what the rollback put back is not noted as Seabass's own");
            std::cout << "case 1 (" << kind(encrypted) << ": an older log goes back after its database) done\n";
        }
        // 2. And with the newer log still there.
        {
            const Library library = makeLibrary(scratch / ("two-" + kind(encrypted)), encrypted);
            Cuts cuts(library);
            const Ran ran = save(library, twoChangesLeavingTheLog(library, cuts));
            cuts.stop();
            check(ran.result.rolledBack, "case 2: rolled back: " + ran.result.error.toStdString());
            check(cuts.settled > 0, "case 2 " + kind(encrypted) + ": the newer log was settled first");
            cuts.judge("case 2 " + kind(encrypted));
            check(stateNow(library) == AsBefore, "case 2 " + kind(encrypted) + ": ends " + stateNow(library));
            check(!ran.noted.wholes.contains(application::normalizedPathKey(pathToUtf8(library.db))),
                  "case 9 " + kind(encrypted) + ": nor is what the settling left");
            std::cout << "case 2 (" << kind(encrypted) << ": the newer log still on the stick) done\n";
        }
        // 3. rollBackSave() with a log that was there before the save.
        {
            Library library = makeLibrary(scratch / ("three-" + kind(encrypted)), encrypted);
            leaveAsKilled(library, One);
            const Files before = filesOf(library.db);
            for (auto &[rows, name] : library.states) {
                name = name == "after change 1" ? AsBefore
                       : name == AsBefore       ? "as before the save, without its log"
                                                : "after the save";
            }
            Cuts cuts(library);
            const Ran ran = save(library, {change("one", library, [&](SaveContext &ctx) {
                                     heldOpen(ctx, library).db.exec(Two);
                                     ctx.onFinish([&](bool) {
                                         cuts.watch();
                                         throw std::runtime_error("the commit was refused");
                                     });
                                     return ChangeOutcome::success();
                                 })});
            cuts.stop();
            check(ran.result.rolledBack, "case 3: rolled back: " + ran.result.error.toStdString());
            cuts.judge("case 3 " + kind(encrypted));
            check(filesOf(library.db) == before, "case 3 " + kind(encrypted) + ": byte for byte as before");
            check(stateNow(library) == AsBefore, "case 3 " + kind(encrypted) + ": ends " + stateNow(library));
            std::cout << "case 3 (" << kind(encrypted) << ": a log from before the save) done\n";
        }
        // 5. SQLite refuses, and a copy cannot be settled either: the log is
        //    set aside, and nothing stays. For a test, and with a log
        //    nothing can read (a folder in its place) or even look at.
        enum class Log { Whole, Unreadable, Unlookable };
        for (const Log log : {Log::Whole, Log::Unreadable, Log::Unlookable}) {
            const Library library = makeLibrary(scratch / ("five-" + kind(encrypted)), encrypted);
            Cuts cuts(library);
            cuts.settling(log == Log::Whole);
            bool made = true;
            const Ran ran = save(library, twoChangesLeavingTheLog(library, cuts, [&] {
                if (log == Log::Unreadable) {
                    fs::remove(beside(library.db, "-wal"));
                    fs::create_directory(beside(library.db, "-wal"));
                } else if (log == Log::Unlookable) {
                    made = testing::makeUnlookable(beside(library.db, "-wal"));
                }
            }));
            if (!made) {
                continue;
            }
            const std::string how = log == Log::Whole        ? ""
                                    : log == Log::Unreadable ? ", a log nothing can read"
                                                             : ", a log nothing can look at";
            cuts.stop();
            check(ran.result.rolledBack, "case 5" + how + ": rolled back: " + ran.result.error.toStdString());
            for (const char *left : {"-wal", "-wal.seabass-aside"}) {
                std::error_code ec;
                const fs::file_type type = fs::symlink_status(beside(library.db, left), ec).type();
                check(type == fs::file_type::not_found || (type == fs::file_type::regular && std::string(left) == "-wal"),
                      "case 5" + how + ": the log that was there is gone (" + left + ")");
            }
            cuts.judge("case 5 " + kind(encrypted) + how);
            check(stateNow(library) == AsBefore, "case 5 " + kind(encrypted) + ": ends " + stateNow(library));
            for (const auto &[name, bytes] : filesOf(library.db)) {
                check(name.find(".seabass-") == std::string::npos, "case 5: " + name + " stays on the stick");
            }
            std::cout << "case 5 (" << kind(encrypted) << ": SQLite refuses to settle" << how << ") done\n";
        }
#if !defined(_WIN32)
        // 6. Another program reads: it opened the database after change 1,
        //    so SQLite may not fold change 2. Windows refuses the replace
        //    altogether while the file is open.
        {
            const Library library = makeLibrary(scratch / ("six-" + kind(encrypted)), encrypted);
            Cuts cuts(library);
            std::optional<Reader> reader;
            const Ran ran =
                save(library, {change("one", library,
                                      [&](SaveContext &ctx) {
                                          heldOpen(ctx, library).db.exec(One);
                                          reader.emplace(library.db, encrypted);
                                          check(reader->reads, "case 6: a reader in the middle of a read");
                                          return ChangeOutcome::success();
                                      }),
                               change("two", library, [&](SaveContext &ctx) {
                                   // As far as the reader lets it: change 1.
                                   heldOpen(ctx, library).db.exec(Two + "PRAGMA wal_checkpoint(PASSIVE);");
                                   cuts.watch();
                                   return refused();
                               })});
            cuts.stop();
            reader.reset();
            check(ran.result.rolledBack, "case 6: rolled back: " + ran.result.error.toStdString());
            check(cuts.settled > 0, "case 6 " + kind(encrypted) + ": the settling was tried");
            cuts.judge("case 6 " + kind(encrypted));
            check(stateNow(library) == AsBefore, "case 6 " + kind(encrypted) + ": ends " + stateNow(library));
            std::cout << "case 6 (" << kind(encrypted) << ": another program reads during the rollback) done\n";
        }
#endif
        // 7. SQLite refuses and the stick is full: nothing goes back, and
        //    the database keeps its own log.
        {
            const Library library = makeLibrary(scratch / ("seven-" + kind(encrypted)), encrypted);
            Cuts cuts(library);
            cuts.settling(true);
            const std::string name = pathToUtf8(library.db.filename());
            const Ran ran = save(library, twoChangesLeavingTheLog(library, cuts, [&] {
                infrastructure::setDurableStepFailureForTests([name](const std::string &path, infrastructure::DurableStep) {
                    return pathToUtf8(pathFromUtf8(path).filename()).starts_with(name) ? ENOSPC : 0;
                });
            }));
            infrastructure::setDurableStepFailureForTests(nullptr);
            cuts.stop();
            std::cout << "  case 7 " << kind(encrypted) << ": said: " << ran.result.error.toStdString() << "\n";
            for (const auto &[file, bytes] : filesOf(library.db)) {
                std::cout << "  case 7 " << kind(encrypted) << ": on the stick: " << file << " " << bytes.size() << "\n";
                check(file == name || file == name + "-wal", "case 7: " + file + " is left on the stick");
            }
            cuts.judge("case 7 " + kind(encrypted));
            check(infrastructure::sidecarHasContent(beside(library.db, "-wal")), "case 7: the database keeps its own log");
            check(stateNow(library) == "after change 2", "case 7 " + kind(encrypted) + ": ends " + stateNow(library));
            check(!ran.result.rolledBack && ran.result.error.contains(QStringLiteral("press Discard and Undo Last Save. It discards your changes"))
                      && ran.result.error.count(QStringLiteral(" library could not be put back: the stick is full")) == 1
                      && !ran.result.error.contains(QStringLiteral(".seabass-restored")) && !ran.result.backups.empty(),
                  "case 7: said so, and the backup is there to undo: " + ran.result.error.toStdString());
            for (const UndoableBackup &backup : ran.result.backups) {
                FilesystemBackupStore store(backup.backupDir.toStdString(), pathToUtf8(library.stick));
                check(store.restore(backup.id.toStdString()), "case 7: the backup restores");
            }
            check(stateNow(library) == AsBefore, "case 7 " + kind(encrypted) + ": undone, " + stateNow(library));
            std::cout << "case 7 (" << kind(encrypted) << ": SQLite refuses, the stick is full) done\n";
        }
        // 8. Pulled for real at each step, with and without the newer log,
        //    and with SQLite refusing to settle it: then the content to put
        //    back may stay beside the database, until the next put-back.
        for (const auto &[leavingTheLog, refuses] : {std::pair{false, false}, std::pair{true, false}, std::pair{true, true}}) {
            const std::string what = "case 8 " + kind(encrypted)
                                     + (refuses ? ", log refused" : leavingTheLog ? ", log left" : ", log folded");
            bool leftBeside = false;
            int pulls = 0;
            for (bool pulled = true; pulled && pulls < 60; ++pulls) {
                pulled = false;
                const Library library = makeLibrary(scratch / "eight" / "stick", encrypted, false, "WAL", true);
                const fs::path away = beside(library.stick, ".away");
                Cuts cuts(library);
                cuts.settling(refuses);
                cuts.onStep = [&](int step) {
                    if (step != pulls) {
                        return false;
                    }
                    const std::string why = testing::pullStick(library.stick, away);
                    check(why.empty(), what + ": " + why);
                    pulled = why.empty();
                    return pulled;
                };
                const Ran ran = save(library, leavingTheLog ? twoChangesLeavingTheLog(library, cuts) : twoChanges(library, cuts));
                if (!pulled) {
                    check(ran.result.rolledBack, what + ": not pulled, rolled back");
                    break;
                }
                const std::string why = testing::putStickBack(away, library.stick);
                check(why.empty(), what + ": " + why);
                const std::string state = stateNow(library);
                std::cout << "  " << what << ", pulled at step " << pulls + 1 << " -> " << state << "\n";
                check(state == AsBefore || state.starts_with("after change ") || state.starts_with("halfway "),
                      what + ": pulled at step " + std::to_string(pulls + 1) + " reads " + state);
                check(!ran.result.backups.empty(), what + ": the backup stays");
                leftBeside = leftBeside || fs::exists(beside(library.db, ".seabass-restored"));
                cuts.settling(false);
                for (const UndoableBackup &backup : ran.result.backups) {
                    FilesystemBackupStore store(backup.backupDir.toStdString(), pathToUtf8(library.stick));
                    check(store.restore(backup.id.toStdString()), what + ": the backup restores");
                }
                check(stateNow(library) == AsBefore,
                      what + ": pulled at step " + std::to_string(pulls + 1) + ", undone, reads " + stateNow(library));
                for (const auto &[name, bytes] : filesOf(library.db)) {
                    check(name.find(".seabass-") == std::string::npos,
                          what + ": pulled at step " + std::to_string(pulls + 1) + ", undone, " + name + " stays");
                }
            }
            check(pulls >= 3, what + ": pulled at several steps (" + std::to_string(pulls) + ")");
            check(leftBeside == refuses, what + ": a pull left the content to put back beside the database, or none did");
            std::cout << what << ": " << pulls << " pulls done\n";
        }
        // 11. SQLite refused, and another program writes the database before
        //     its log is set aside, or right after; or before the database
        //     settled in a copy is in place, or right after.
        //     The latter two need a reader, so not on Windows (see case 6).
        for (const auto &[logIsAside, withReader, inOneStep] : {
                 std::tuple{false, false, false},
                 std::tuple{true, false, false},
                 std::tuple{false, false, true},
                 std::tuple{true, false, true},
#if !defined(_WIN32)
                 std::tuple{false, true, false},
                 std::tuple{true, true, false},
                 std::tuple{false, true, true},
                 std::tuple{true, true, true},
#endif
             }) {
            const std::string what = "case 11 " + kind(encrypted)
                                     + (withReader ? (logIsAside ? ", copy in place" : ", copy beside")
                                                   : (logIsAside ? ", log aside" : ", log in place"))
                                     + (inOneStep ? ", in one step" : "");
            std::optional<testing::OneTimeStep> step;
            if (inOneStep) {
                step.emplace(std::chrono::seconds(1));
            }
            const Library library = makeLibrary(scratch / ("eleven-" + kind(encrypted)), encrypted);
            Cuts cuts(library);
            cuts.settling(!withReader);
#if !defined(_WIN32)
            std::optional<Reader> reader;
#endif
            bool copyWasThere = false;
            bool wrote = false;
            infrastructure::fileIsOpenForTesting() = [&](const std::string &file) {
                const fs::path copy = beside(library.db, ".seabass-restored");
                const std::string log = pathToUtf8(beside(library.db, "-wal"));
                copyWasThere = copyWasThere || fs::exists(copy);
                bool now = false;
                if (withReader) {
                    now = logIsAside ? copyWasThere && !fs::exists(copy) && file == log : fs::exists(copy) && file == pathToUtf8(library.db);
                } else {
                    now = logIsAside ? fs::exists(beside(library.db, "-wal.seabass-aside")) && file == pathToUtf8(library.db)
                                     : fs::exists(copy) && file == log;
                }
                if (!wrote && now) {
                    wrote = true;
                    Connection other(library.db, encrypted);
                    other.db.exec("INSERT INTO t VALUES (9001, 'theirs', 'x');");
                }
                return false;
            };
            const Ran ran = save(library, twoChangesLeavingTheLog(library, cuts, [&] {
#if !defined(_WIN32)
                if (withReader) {
                    reader.emplace(library.db, encrypted);
                    check(reader->reads, what + ": a reader in the middle of a read");
                }
#endif
            }));
#if !defined(_WIN32)
            reader.reset();
#endif
            const Found found = openedByAPlayer(library.db, encrypted);
            std::cout << "  " << what << ": " << (found.problem.empty() ? found.rows : "DAMAGED (" + found.problem + ")")
                      << "; said: " << ran.result.error.toStdString() << "\n";
            check(wrote, what + ": the other program wrote in between");
            check(found.problem.empty() && found.rows.find("theirs:1:") != std::string::npos,
                  what + ": what it wrote stays, whole: " + found.rows + found.problem);
            check(ran.result.error.contains(QStringLiteral("another program changed")), what + ": and that is said");
            check(!fs::exists(beside(library.db, ".seabass-restored")), what + ": nothing is left to put back");
            std::cout << what << " (another program writes meanwhile: left as it is) done\n";
        }
        // 11, where nothing was in the way of the settling, or nothing had to
        // be settled: the whole older database is written beside the one on
        // the stick, and right then the other program writes.
        // Ahead: how far the one step is, in seconds; none for real times.
        for (const auto &[restoring, withLog, ahead] :
             {std::tuple{false, true, 0}, std::tuple{false, false, 0}, std::tuple{true, true, 0}, std::tuple{true, false, 0},
              std::tuple{false, true, 1}, std::tuple{false, false, 1}, std::tuple{true, true, 1}, std::tuple{true, false, 1},
              std::tuple{false, false, 3600}, std::tuple{true, true, 3600}}) {
            const std::string what = "case 11 " + kind(encrypted) + (restoring ? ", undo" : ", rollback")
                                     + (withLog ? ", log settled" : ", no log")
                                     + (ahead > 0 ? ", in one step " + std::to_string(ahead) + " s ahead" : "");
            std::optional<testing::OneTimeStep> step;
            if (ahead > 0) {
                step.emplace(std::chrono::seconds(ahead));
            }
            const Library library = makeLibrary(scratch / ("eleven-ready-" + kind(encrypted)), encrypted);
            Cuts cuts(library);
            const std::string temp = pathToUtf8(library.db.filename()) + ".tmp-seabass-write";
            bool wrote = false;
            const auto theyWrite = [&] {
                infrastructure::setDurableStepFailureForTests([&](const std::string &path, infrastructure::DurableStep step) {
                    if (!wrote && step == infrastructure::DurableStep::Flush
                        && pathToUtf8(pathFromUtf8(path).filename()) == temp) {
                        wrote = true;
                        Connection other(library.db, encrypted);
                        other.db.exec("INSERT INTO t VALUES (9001, 'theirs', 'x');");
                    }
                    return 0;
                });
            };
            const auto two = [&] {
                // The database itself must change, or it is not put back.
                {
                    Connection connection(library.db, encrypted);
                    connection.db.exec(withLog ? TwoFirst : Two);
                }
                if (withLog) {
                    leaveAsKilled(library, TwoSecond);
                }
            };
            std::string said;
            if (restoring) {
                const Ran ran = save(library, {change("two", library, [&](SaveContext &) {
                                         two();
                                         return ChangeOutcome::success();
                                     })});
                check(ran.result.error.isEmpty() && ran.result.backups.size() == 1,
                      what + ": saved, with one backup: " + ran.result.error.toStdString());
                theyWrite();
                for (const UndoableBackup &backup : ran.result.backups) {
                    FilesystemBackupStore store(backup.backupDir.toStdString(), pathToUtf8(library.stick));
                    check(!store.restore(backup.id.toStdString()), what + ": the restore stops");
                    said = store.lastRestoreError();
                }
            } else {
                const Ran ran = save(library, {change("two", library, [&](SaveContext &) {
                                         two();
                                         theyWrite();
                                         return refused();
                                     })});
                check(!ran.result.rolledBack && !ran.result.backups.empty(), what + ": not rolled back, the backup stays");
                said = ran.result.error.toStdString();
            }
            infrastructure::setDurableStepFailureForTests(nullptr);
            const Found found = openedByAPlayer(library.db, encrypted);
            std::cout << "  " << what << ": " << (found.problem.empty() ? found.rows : "DAMAGED (" + found.problem + ")")
                      << "; said: " << said << "\n";
            check(wrote, what + ": the other program wrote in between");
            check((cuts.settled > 0) == withLog, what + ": the log was settled where there was one");
            check(found.problem.empty() && found.rows.find("theirs:1:") != std::string::npos,
                  what + ": what it wrote stays, whole: " + found.rows + found.problem);
            check(said.find("another program changed") != std::string::npos, what + ": and that is said: " + said);
            for (const auto &[name, bytes] : filesOf(library.db)) {
                check(name.find("seabass") == std::string::npos, what + ": " + name + " stays on the stick");
            }
            std::cout << what << " (another program writes meanwhile: left as it is) done\n";
        }
        // 15. The last look reads the database, and cannot; or has no need to.
        for (const bool hidden : {true, false}) {
            const std::string what = "case 15 " + kind(encrypted) + (hidden ? ", not readable" : ", an older time");
            const Library library = makeLibrary(scratch / ("fifteen-" + kind(encrypted)), encrypted);
            const testing::OneTimeStep step(std::chrono::seconds(hidden ? 1 : -10));
            Cuts cuts(library);
            const std::string temp = pathToUtf8(library.db.filename()) + ".tmp-seabass-write";
            bool reached = false;
            std::uint64_t readBefore = 0;
            const Ran ran = save(library, {change("two", library, [&](SaveContext &) {
                                     {
                                         Connection connection(library.db, encrypted);
                                         connection.db.exec(Two);
                                     }
                                     readBefore = infrastructure::undoFingerprintBytesRead();
                                     infrastructure::setDurableStepFailureForTests(
                                         [&](const std::string &path, infrastructure::DurableStep at) {
                                             if (!reached && at == infrastructure::DurableStep::Flush
                                                 && pathToUtf8(pathFromUtf8(path).filename()) == temp) {
                                                 reached = true;
                                                 if (hidden) {
                                                     infrastructure::readStopsAtForTesting() = [&](const std::string &file) {
                                                         return pathFromUtf8(file) == library.db ? std::optional<std::size_t>(0)
                                                                                                 : std::nullopt;
                                                     };
                                                 }
                                             }
                                             return 0;
                                         });
                                     return refused();
                                 })});
            const std::uint64_t readBytes = infrastructure::undoFingerprintBytesRead() - readBefore;
            infrastructure::readStopsAtForTesting() = nullptr;
            infrastructure::setDurableStepFailureForTests(nullptr);
            const std::string said = ran.result.error.toStdString();
            std::cout << "  " << what << ": " << stateNow(library) << ", " << readBytes << " bytes read; said: " << said << "\n";
            check(reached, what + ": the content was written beside it");
            check(said.find("another program") == std::string::npos, what + ": nobody is blamed: " + said);
            if (hidden) {
                check(!ran.result.rolledBack && !ran.result.backups.empty(), what + ": not rolled back, the backup stays");
                check(said.find("could not check it for changes first") != std::string::npos, what + ": and that is said: " + said);
                check(stateNow(library) != AsBefore, what + ": nothing is put over it");
            } else {
                check(ran.result.rolledBack && stateNow(library) == AsBefore, what + ": rolled back");
                check(readBytes == 0, what + ": not read for the last look");
            }
            std::cout << what << " done\n";
        }
        // 16. At the last look another program has the database open with no
        //     sharing; it writes it in the same step and closes it before the
        //     replace. And one that only had it open.
        for (const bool writes : {true, false}) {
            const std::string what = "case 16 " + kind(encrypted) + (writes ? ", held and written" : ", held");
            const Library library = makeLibrary(scratch / ("sixteen-" + kind(encrypted)), encrypted);
            const testing::OneTimeStep step(std::chrono::seconds(1));
            Cuts cuts(library);
            const std::string temp = pathToUtf8(library.db.filename()) + ".tmp-seabass-write";
            std::atomic<bool> holds{false};
            bool let = false;
            std::string theirs;
            infrastructure::fileIsUnreadableForTesting() = [&](const std::string &file) {
                return holds && pathFromUtf8(file) == library.db;
            };
            infrastructure::fileIsOpenForTesting() = [&](const std::string &file) {
                if (!holds || pathFromUtf8(file) != library.db) {
                    return false;
                }
                holds = false;
                let = true;
                if (writes) {
                    // Never the byte that is there: an encrypted page ends
                    // in a checksum, so any one value is there now and then.
                    const char last = read(library.db).back();
                    std::fstream db(library.db, std::ios::in | std::ios::out | std::ios::binary);
                    db.seekp(-1, std::ios::end);
                    db.put(static_cast<char>(last ^ 1));
                    db.close();
                    theirs = read(library.db);
                }
                return true;
            };
            const Ran ran = save(library, {change("two", library, [&](SaveContext &) {
                                     {
                                         Connection connection(library.db, encrypted);
                                         connection.db.exec(Two);
                                     }
                                     infrastructure::setDurableStepFailureForTests(
                                         [&](const std::string &path, infrastructure::DurableStep at) {
                                             if (!let && at == infrastructure::DurableStep::Flush
                                                 && pathToUtf8(pathFromUtf8(path).filename()) == temp) {
                                                 holds = true;
                                             }
                                             return 0;
                                         });
                                     return refused();
                                 })});
            infrastructure::fileIsUnreadableForTesting() = nullptr;
            infrastructure::fileIsOpenForTesting() = nullptr;
            infrastructure::setDurableStepFailureForTests(nullptr);
            const std::string said = ran.result.error.toStdString();
            std::cout << "  " << what << ": rolled back " << ran.result.rolledBack << ", said: " << said << "\n";
            check(let, what + ": held at the last look");
            if (writes) {
                check(read(library.db) == theirs, what + ": what it wrote stays");
                check(said.find("another program") != std::string::npos, what + ": and that is said: " + said);
            } else {
                check(ran.result.rolledBack && stateNow(library) == AsBefore, what + ": let go, it is put back: " + said);
            }
            std::cout << what << " done\n";
        }
        // 17. The same while the content is written beside a database whose
        //     log SQLite could not settle: the other program puts a database
        //     of its own there. Our log beside it would be played into it by
        //     the next program that opens it. `early`: it has the database
        //     from before Seabass first looks at it, and lets go before
        //     Seabass asks.
        //     `full`: the content cannot be written beside it, for want of
        //     room, while the other program has the database.
        struct Seventeen
        {
            bool inOneStep;
            bool early;
            bool full;
        };
        for (const auto &[inOneStep, early, full] : {Seventeen{true, false, false}, Seventeen{false, false, false}, Seventeen{true, true, false},
                                                     Seventeen{false, true, false}, Seventeen{true, false, true}, Seventeen{false, false, true}}) {
            const std::string what = "case 17 " + kind(encrypted) + (inOneStep ? ", in one step" : "") + (early ? ", held early" : "")
                                     + (full ? ", the stick is full" : "");
            const Library library = makeLibrary(scratch / ("seventeen-" + kind(encrypted)), encrypted);
            const fs::path own = scratch / "seventeen-theirs" / library.db.filename();
            write(own, read(library.db));
            {
                Connection other(own, encrypted);
                other.db.exec("INSERT INTO t VALUES (9001, 'theirs', 'x');");
                if (early) {
                    // Of another size: with no time to go by, that is all
                    // that tells for one held at the first look.
                    other.db.exec("CREATE TABLE more AS SELECT hex(zeroblob(50000)) AS filler;");
                }
            }
            const std::string theirs = read(own);
            check(!fs::exists(beside(own, "-wal")), what + ": theirs is whole in one file");
            const Found alone = openedByAPlayer(own, encrypted);
            std::optional<testing::OneTimeStep> step;
            if (inOneStep) {
                step.emplace(std::chrono::seconds(1));
            }
            std::atomic<bool> holds{false};
            bool let = false;
            Cuts cuts(library);
            if (early) {
                FilesystemBackupStore::setSettleHooksForTesting([&](const std::string &) { holds = !let; }, {}, true);
            } else {
                cuts.settling(true);
            }
            infrastructure::fileIsUnreadableForTesting() = [&](const std::string &file) {
                return holds && pathFromUtf8(file) == library.db;
            };
            infrastructure::fileIsOpenForTesting() = [&](const std::string &file) {
                if (!holds || pathFromUtf8(file) != library.db) {
                    return false;
                }
                if (early) {
                    return true;
                }
                holds = false;
                let = true;
                write(library.db, theirs);
                return true;
            };
            infrastructure::setDurableStepFailureForTests([&](const std::string &path, infrastructure::DurableStep) {
                if (let || path.find(".seabass-restored") == std::string::npos) {
                    return 0;
                }
                holds = !early;
                if (early) {
                    let = true;
                    write(library.db, theirs);
                }
                return full ? ENOSPC : 0;
            });
            const Ran ran = save(library, twoChangesLeavingTheLog(library, cuts));
            infrastructure::fileIsUnreadableForTesting() = nullptr;
            infrastructure::fileIsOpenForTesting() = nullptr;
            infrastructure::setDurableStepFailureForTests(nullptr);
            const std::string said = ran.result.error.toStdString();
            check(let, what + ": the other program wrote it");
            check(!fs::exists(beside(library.db, "-wal")), what + ": our log is not beside it");
            const Found found = openedByAPlayer(library.db, encrypted);
            std::cout << "  " << what << ": " << (found.problem.empty() ? found.rows : "DAMAGED (" + found.problem + ")")
                      << "; said: " << said << "\n";
            check(alone.problem.empty() && alone.rows.find("theirs:1:") != std::string::npos && found.problem.empty()
                      && found.rows == alone.rows,
                  what + ": it reads as theirs, with no row of ours: " + found.rows + found.problem);
            check(said.find("another program") != std::string::npos, what + ": and that is said: " + said);
            std::cout << what << " done\n";
        }
        // 12. SQLite refused, and the log can no longer be looked at.
        {
            const std::string what = "case 12 " + kind(encrypted);
            const Library library = makeLibrary(scratch / ("twelve-" + kind(encrypted)), encrypted);
            Cuts cuts(library);
            cuts.settling(true);
            const fs::path log = beside(library.db, "-wal");
            bool reached = false;
            bool made = false;
            infrastructure::fileIsOpenForTesting() = [&](const std::string &file) {
                if (!reached && file == pathToUtf8(log) && fs::exists(beside(library.db, ".seabass-restored"))) {
                    reached = true;
                    made = testing::makeUnlookable(log);
                }
                return false;
            };
            const Ran ran = save(library, twoChangesLeavingTheLog(library, cuts));
            check(reached, what + ": it was about to be set aside");
            if (made) {
                const std::string said = ran.result.error.toStdString();
                std::cout << "  " << what << ": rolled back " << ran.result.rolledBack << ", said: " << said << "\n";
                check(said.find("another program") == std::string::npos, what + ": nobody is blamed: " + said);
                check(!fs::exists(beside(library.db, ".seabass-restored")), what + ": nothing is left to put back");
                check(ran.result.rolledBack || !ran.result.backups.empty(), what + ": back, or the backup stays");
                for (const UndoableBackup &backup : ran.result.rolledBack ? std::vector<UndoableBackup>() : ran.result.backups) {
                    FilesystemBackupStore store(backup.backupDir.toStdString(), pathToUtf8(library.stick));
                    check(store.restore(backup.id.toStdString()), what + ": the backup restores");
                }
                check(stateNow(library) == AsBefore, what + ": ends " + stateNow(library));
            }
            std::cout << what << " (the log can no longer be looked at: nobody blamed) done\n";
        }
        // 13. The database cannot be looked at.
        {
            const std::string what = "case 13 " + kind(encrypted);
            const Library library = makeLibrary(scratch / ("thirteen-" + kind(encrypted)), encrypted);
            Cuts cuts(library);
            bool made = false;
            const Ran ran = save(library, twoChangesLeavingTheLog(library, cuts, [&] { made = testing::makeUnlookable(library.db); }));
            cuts.stop();
            if (made) {
                check(ran.result.rolledBack, what + ": rolled back: " + ran.result.error.toStdString());
                cuts.judge(what, true);
                check(stateNow(library) == AsBefore, what + ": ends " + stateNow(library));
            }
            std::cout << what << " (the database cannot be looked at) done\n";
        }
        // 14. The database stops answering during the put-back: it is moved
        //     away and a link loop takes its place. Then nothing can be
        //     written under its name either, so the save's own rollback,
        //     which finds it so from the start, does not get further.
        {
            const std::string what = "case 14 " + kind(encrypted);
            const Library library = makeLibrary(scratch / ("fourteen-" + kind(encrypted)), encrypted);
            Cuts cuts(library);
            cuts.settling(true);
            const std::string name = pathToUtf8(library.db.filename());
            const fs::path log = beside(library.db, "-wal");
            const fs::path away = scratch / "fourteen-away.db";
            std::string itsLog;
            bool reached = false;
            bool made = false;
            infrastructure::fileIsOpenForTesting() = [&](const std::string &file) {
                if (!reached && file == pathToUtf8(log) && fs::exists(beside(library.db, ".seabass-restored"))) {
                    reached = true;
                    itsLog = read(log);
                    fs::copy_file(library.db, away, fs::copy_options::overwrite_existing);
                    made = testing::makeUnlookable(library.db);
                }
                return false;
            };
            // Of the database only: its logs can be written.
            infrastructure::setDurableStepFailureForTests([&](const std::string &path, infrastructure::DurableStep) {
                return made && pathToUtf8(pathFromUtf8(path).filename()).starts_with(name + ".") ? EIO : 0;
            });
            const Ran ran = save(library, twoChangesLeavingTheLog(library, cuts));
            infrastructure::setDurableStepFailureForTests(nullptr);
            check(reached, what + ": its log was about to be set aside");
            if (made) {
                std::cout << "  " << what << ": said: " << ran.result.error.toStdString() << "\n";
                check(!ran.result.rolledBack && !ran.result.backups.empty(), what + ": not back, and the backup stays");
                check(!ran.result.error.contains(QStringLiteral("another program")), what + ": nobody is blamed");
                check(ran.result.error.contains(QStringLiteral(" library could not be put back: Seabass could not check it for changes first")),
                      what + ": says why");
                check(!itsLog.empty() && read(log) == itsLog, what + ": its log is as it was, byte for byte");
                for (const char *other : {"-wal.seabass-stale", "-wal.seabass-aside", ".seabass-restored"}) {
                    check(!fs::exists(beside(library.db, other)), what + ": no " + name + other);
                }
                // It answers again.
                fs::remove(library.db);
                fs::rename(away, library.db);
                check(stateNow(library) == "after change 2", what + ": reads " + stateNow(library));
                for (const UndoableBackup &backup : ran.result.backups) {
                    FilesystemBackupStore store(backup.backupDir.toStdString(), pathToUtf8(library.stick));
                    check(store.restore(backup.id.toStdString()), what + ": the backup restores");
                }
                check(stateNow(library) == AsBefore, what + ": undone, " + stateNow(library));
            }
            std::cout << what << " (the database stops answering: it keeps its log) done\n";
        }
        // 10. While the guard of a database made on the computer compares
        //     its bytes, a settling would read as another program's work.
        {
            const Library library = makeLibrary(scratch / ("ten-" + kind(encrypted)), encrypted);
            Cuts cuts(library);
            const Ran ran = save(library, {change("one", library, [&](SaveContext &ctx) {
                                     leaveAsKilled(library, Two);
                                     ctx.beforeScratchCopy(pathToUtf8(library.db));
                                     cuts.watch();
                                     return refused();
                                 })});
            cuts.stop();
            check(cuts.settled == 0, "case 10: not settled");
            check(ran.result.rolledBack && stateNow(library) == AsBefore,
                  "case 10: put back all the same, " + stateNow(library) + ": " + ran.result.error.toStdString());
            std::cout << "case 10 (" << kind(encrypted) << ": a guarded database is not settled) done\n";
        }
    }

    // 4. A hot journal the failed change left: its own database needs it.
    {
        const Library library = makeLibrary(scratch / "four", false, true, "DELETE");
        Cuts cuts(library);
        const Ran ran = save(library, {change("one", library, [&](SaveContext &) {
                                 // Halfway a transaction, its pages already on the stick.
                                 leaveAsKilled(library, "PRAGMA cache_size=4; BEGIN; " + TwoFirstBody + TwoSecondBody);
                                 check(infrastructure::sidecarHasContent(beside(library.db, "-journal")),
                                       "case 4: a hot journal is left");
                                 cuts.watch();
                                 return refused();
                             })});
        cuts.stop();
        check(ran.result.rolledBack, "case 4: rolled back: " + ran.result.error.toStdString());
        cuts.judge("case 4");
        check(stateNow(library) == AsBefore, "case 4: ends " + stateNow(library));
        std::cout << "case 4 (m.db with a hot journal) done\n";
    }

    if (failures > 0) {
        std::cerr << "rollback_cut_off_test: " << failures << " FAILED\n";
        return 1;
    }
    std::cout << "rollback_cut_off_test: all passed\n";
    return 0;
}
