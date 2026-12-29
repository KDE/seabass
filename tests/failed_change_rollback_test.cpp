// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A change lands whole or not at all. On RV2 a Clean Up change removed a
// file's Engine row, then failed on Device Library Plus, and the save
// committed the Engine half anyway: the stick was left listing the file in
// rekordbox and nowhere in Engine. Each case here fails a change after it
// has written something and checks that exactly the changes before it
// remain -- on a plain file, through a scratch copy, and in a WAL database
// whose writer is still open.

#include <QString>
#include <QStringList>

#include <algorithm>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#if !defined(_WIN32)
#include <unistd.h>
#endif

#include "application/path_key.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "domain/track.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/restore_backups_change.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/whole_file.hpp"

#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::gui;
using seabass::application::CancellationToken;
using namespace seabass::infrastructure::onelibrary;
namespace fs = std::filesystem;

namespace
{

class ScriptedChange : public PendingChange
{
public:
    ScriptedChange(QString id, std::vector<std::string> declared, std::function<ChangeOutcome(SaveContext &)> run)
        : m_id(std::move(id)), m_declared(std::move(declared)), m_run(std::move(run))
    {
    }
    QString id() const override { return m_id; }
    QString description() const override { return "apply " + m_id; }
    QString unit() const override { return "tracks"; }
    QStringList formatsTouched() const override { return {"rekordbox"}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override
    {
        std::vector<BackupTarget> targets;
        for (const auto &file : m_declared) {
            targets.push_back({file, "rollback-test"});
        }
        return targets;
    }
    ChangeOutcome apply(SaveContext &ctx) override { return m_run(ctx); }

private:
    QString m_id;
    std::vector<std::string> m_declared;
    std::function<ChangeOutcome(SaveContext &)> m_run;
};

// Puts a song where nothing has its name, as an import does.
class SongChange : public ScriptedChange
{
public:
    SongChange(QString id, const fs::path &song, std::function<ChangeOutcome(SaveContext &)> run)
        : ScriptedChange(std::move(id), {}, std::move(run)), m_song(pathToUtf8(song))
    {
    }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override
    {
        BackupTarget target{m_song, "rollback-test"};
        target.removeOnRestoreIfAbsent = true;
        target.onlyWhereFree = true;
        return {target};
    }

private:
    std::string m_song;
};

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

int64_t cueCount(const fs::path &dbPath, int64_t contentId)
{
    SqlCipherLibrary lib;
    SqlCipherDb db(lib, pathToUtf8(dbPath), /*readOnly=*/true);
    db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(pathToUtf8(dbPath)));
    SqlCipherStatement count(db, "SELECT count(*) FROM cue WHERE content_id = ?");
    count.bindInt64(1, contentId);
    count.step();
    return count.columnInt64(0);
}

}  // namespace

// A case's scratch stick: emptied when the case starts, removed when its
// block ends. Declared first in the block so it is destroyed last -- after
// the SaveContext, whose operation log keeps Seabass/seabass.log open for
// as long as it lives. POSIX removes an open file; Windows refuses ("used
// by another process"), and a remove_all() inside the block threw there.
// The minimal WAL exportLibrary.db both rollback cases write through.
void makeWalFixture(const std::filesystem::path &dbPath)
{
    SqlCipherLibrary lib;
    SqlCipherDb db(lib, pathToUtf8(dbPath), /*readOnly=*/false);
    db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(pathToUtf8(dbPath)));
    db.exec("PRAGMA journal_mode = WAL;");
    db.exec("CREATE TABLE content(content_id integer primary key, title varchar, path varchar);");
    db.exec("CREATE TABLE cue(cue_id integer primary key, content_id integer, kind integer, "
            "colorTableIndex integer, cueComment varchar, isActiveLoop integer, inUsec integer, "
            "outUsec integer);");
    db.exec("CREATE TABLE hotCueBankList_cue(hotCueBankList_id integer, cue_id integer, sequenceNo integer);");
    db.exec("INSERT INTO content VALUES (1, 'One', '/Contents/One.mp3'), (2, 'Two', '/Contents/Two.mp3');");
}

struct ScratchStick
{
    fs::path path;
    explicit ScratchStick(fs::path p) : path(std::move(p)) { fs::remove_all(path); }
    ~ScratchStick()
    {
        std::error_code ec;
        fs::remove_all(path, ec);
        if (ec) {
            std::cerr << "warning: could not remove " << pathToUtf8(path) << ": " << ec.message() << "\n";
        }
    }
    ScratchStick(const ScratchStick &) = delete;
    ScratchStick &operator=(const ScratchStick &) = delete;
};

int main()
{
    auto &noProgress = application::NullProgressReporter::instance();

    // 1. Plain files. The failing change's writes are undone, including a
    //    file it created and one it wrote without declaring (protected on
    //    the way), and so is the change before it: a save lands whole or
    //    not at all.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_failed_change_rollback_plain");
        const fs::path &stick = scratch.path;
        fs::path pdb = stick / "PIONEER" / "rekordbox" / "export.pdb";
        fs::path anlz = stick / "PIONEER" / "USBANLZ" / "P001" / "ANLZ0000.EXT";
        fs::path extra = stick / "PIONEER" / "USBANLZ" / "P002" / "ANLZ0000.EXT";
        fs::path created = stick / "Seabass" / "pending-deletions.jsonl";
        write(pdb, "pdb-original");
        write(anlz, "anlz-original");
        write(extra, "extra-original");

        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, pathToQString(stick / "PIONEER"), {});
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<ScriptedChange>("a", std::vector<std::string>{pathToUtf8(pdb)}, [&](SaveContext &) {
                write(pdb, "pdb-from-a");
                return ChangeOutcome::success();
            }),
            std::make_shared<ScriptedChange>("b", std::vector<std::string>{pathToUtf8(pdb), pathToUtf8(anlz)},
                                             [&](SaveContext &c) {
                                                 write(pdb, "pdb-from-b");
                                                 write(anlz, "anlz-from-b");
                                                 c.protectForThisChange(pathToUtf8(extra));
                                                 write(extra, "extra-from-b");
                                                 c.protectForThisChange(pathToUtf8(created));
                                                 write(created, "line from b\n");
                                                 return ChangeOutcome::failure("the second catalog refused");
                                             }),
        };
        auto result = runSaveLoop(changes, ctx);
        assert(result.appliedIds.isEmpty() && result.rolledBack);
        assert(result.failedId == "b");
        assert(result.error == "the second catalog refused");
        assert(read(pdb) == "pdb-original" && "the change before the failure goes back too");
        assert(read(anlz) == "anlz-original");
        assert(read(extra) == "extra-original");
        assert(!fs::exists(created));
        const std::string log = read(stick / "Seabass" / "seabass.log");
        assert(log.find("put back 4 file(s)") != std::string::npos);
        assert(log.find("put the stick back as it was before this save") != std::string::npos);
        std::cout << "case 1 (a failed change's writes are put back, and the save's before it) OK\n";
    }

    // 2. A change that throws is rolled back the same way.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_failed_change_rollback_throw");
        const fs::path &stick = scratch.path;
        fs::path pdb = stick / "PIONEER" / "rekordbox" / "export.pdb";
        write(pdb, "pdb-original");
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, pathToQString(stick / "PIONEER"), {});
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<ScriptedChange>("a", std::vector<std::string>{pathToUtf8(pdb)}, [&](SaveContext &) {
                write(pdb, "pdb-from-a");
                throw std::runtime_error("boom");
                return ChangeOutcome::success();
            }),
        };
        auto result = runSaveLoop(changes, ctx);
        assert(result.appliedIds.isEmpty() && result.error == "boom");
        assert(read(pdb) == "pdb-original");
        std::cout << "case 2 (a throwing change is put back too) OK\n";
    }

    // 3. Through a scratch copy. Both changes write the copy, not the stick;
    //    the second fails, so the save goes back whole and the copy is not
    //    committed at all: the first change's update stays off the stick
    //    with the second's.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_failed_change_rollback_scratch");
        const fs::path &stick = scratch.path;
        fs::path engineLibrary = stick / "Engine Library";
        fs::path mdb = engineLibrary / "Database2" / "m.db";
        write(mdb, std::string(1 << 20, 'o'));

        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, {}, pathToQString(engineLibrary));
        auto writeThroughSession = [&](SaveContext &c, char fill) {
            FormatWriteSession &session =
                sharedFormatWriteSession(c, "engine", pathToUtf8(engineLibrary), 100000, "rollback-test");
            assert(session.usesScratch());
            write(pathFromUtf8(session.writeRoot()) / "Database2" / "m.db", std::string(1 << 20, fill));
            session.noteItemApplied();
        };
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<ScriptedChange>("a", std::vector<std::string>{pathToUtf8(mdb)}, [&](SaveContext &c) {
                writeThroughSession(c, 'a');
                return ChangeOutcome::success();
            }),
            std::make_shared<ScriptedChange>("b", std::vector<std::string>{pathToUtf8(mdb)}, [&](SaveContext &c) {
                writeThroughSession(c, 'b');
                return ChangeOutcome::failure("no Engine track with id=546");
            }),
        };
        auto result = runSaveLoop(changes, ctx);
        assert(result.appliedIds.isEmpty() && result.rolledBack);
        assert(read(mdb) == std::string(1 << 20, 'o') && "neither change reached the stick");
        const std::string log = read(stick / "Seabass" / "seabass.log");
        assert(log.find("discarding the engine scratch copy (1 update(s))") != std::string::npos);
        assert(log.find("committed the engine scratch copy") == std::string::npos);
        std::cout << "case 3 (a failed save commits no scratch copy, not even what landed in it) OK\n";
    }

    // 4. A WAL database with its writer still open. Putting the file back
    //    while the connection lives would let its close write the failed
    //    change's WAL frames straight back in, so this is the case that
    //    proves the writers are closed first. Both changes go back: the
    //    save lands whole or not at all.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_failed_change_rollback_wal");
        const fs::path &stick = scratch.path;
        fs::path pioneer = stick / "PIONEER";
        fs::create_directories(pioneer / "rekordbox");
        const fs::path dbPath = pathFromUtf8(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneer)));
        {
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, pathToUtf8(dbPath), /*readOnly=*/false);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(pathToUtf8(dbPath)));
            db.exec("PRAGMA journal_mode = WAL;");
            db.exec("CREATE TABLE content(content_id integer primary key, title varchar, path varchar);");
            db.exec("CREATE TABLE cue(cue_id integer primary key, content_id integer, kind integer, "
                    "colorTableIndex integer, cueComment varchar, isActiveLoop integer, inUsec integer, "
                    "outUsec integer);");
            db.exec("CREATE TABLE hotCueBankList_cue(hotCueBankList_id integer, cue_id integer, sequenceNo integer);");
            db.exec("INSERT INTO content VALUES (1, 'One', '/Contents/One.mp3'), (2, 'Two', '/Contents/Two.mp3');");
        }
        const std::vector<domain::CuePoint> cues = {
            domain::CuePoint{domain::CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", ""},
            domain::CuePoint{domain::CuePoint::Kind::Hot, 2, 2000.0, "#00FF00", ""},
        };

        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, pathToQString(pioneer), {});
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<ScriptedChange>("a", std::vector<std::string>{pathToUtf8(dbPath)}, [&](SaveContext &c) {
                sharedOneLibraryWriter(c, pathToUtf8(pioneer)).writeCuesForPath(pathToUtf8(stick / "Contents" / "One.mp3"), cues);
                return ChangeOutcome::success();
            }),
            std::make_shared<ScriptedChange>("b", std::vector<std::string>{pathToUtf8(dbPath)}, [&](SaveContext &c) {
                sharedOneLibraryWriter(c, pathToUtf8(pioneer)).writeCuesForPath(pathToUtf8(stick / "Contents" / "Two.mp3"), cues);
                return ChangeOutcome::failure("Device Library Plus refused the next write");
            }),
        };
        auto result = runSaveLoop(changes, ctx);
        assert(result.appliedIds.isEmpty() && result.rolledBack);
        // Both changes' frames gone: a writer still open at the restore
        // would have written them straight back in on close.
        assert(cueCount(dbPath, 1) == 0 && "a went back with the save");
        assert(cueCount(dbPath, 2) == 0);
        std::cout << "case 4 (a WAL database is put back with its writer closed first) OK\n";
    }

    // 5. The change that fails never touched the WAL database, but an
    //    earlier one wrote it. The rollback's fold used to be keyed to the
    //    FAILING change's protected files, so nothing folded here: change
    //    a's rows were reported applied while they sat in a -wal that a
    //    player reading exportLibrary.db alone would not see. Since a save
    //    goes back whole, a's rows go back too: the database and its log
    //    end byte for byte as they were before the save.
    //
    //    Not on Windows: the reader this case holds open across the save
    //    keeps the database and its -wal from being replaced there, so the
    //    rollback cannot run and the save says so ("could not put back
    //    ...exportLibrary.db-wal", and to press Discard and Undo Last Save).
    //    A second program with the catalog open during a save is
    //    not something Windows lets us support (Sebastian, 2026-11-07).
#if !defined(_WIN32)
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_failed_change_rollback_wal_other");
        const fs::path &stick = scratch.path;
        fs::path pioneer = stick / "PIONEER";
        fs::create_directories(pioneer / "rekordbox");
        const fs::path dbPath = pathFromUtf8(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneer)));
        makeWalFixture(dbPath);
        const fs::path unrelated = stick / "unrelated.txt";
        write(unrelated, "before");

        const std::vector<domain::CuePoint> cues = {
            domain::CuePoint{domain::CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", ""},
        };
        // A reader with an open read transaction for the whole save. WAL
        // allows one writer alongside readers, so change a still writes --
        // but the writer's close-time checkpoint is PASSIVE, takes no busy
        // handler and gives up, which is the state finding 1 is about: in a
        // quiet test SQLite folds the log on close by itself and the check
        // would pass with the fold deleted.
        SqlCipherLibrary readerLib;
        std::optional<SqlCipherDb> reader;
        reader.emplace(readerLib, pathToUtf8(dbPath), /*readOnly=*/true);
        reader->exec(oneLibraryKeyPragma(pathToUtf8(dbPath)));
        std::optional<SqlCipherStatement> holdOpen;
        holdOpen.emplace(*reader, "SELECT content_id, title FROM content;");
        assert(holdOpen->step() && "the reader holds a read transaction open across the save");

        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, pathToQString(pioneer), {});
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<ScriptedChange>("a", std::vector<std::string>{pathToUtf8(dbPath)}, [&](SaveContext &c) {
                sharedOneLibraryWriter(c, pathToUtf8(pioneer)).writeCuesForPath(pathToUtf8(stick / "Contents" / "One.mp3"), cues);
                return ChangeOutcome::success();
            }),
            // Declares only the unrelated file: exportLibrary.db is nowhere
            // in this change's checkpoints.
            std::make_shared<ScriptedChange>("b", std::vector<std::string>{pathToUtf8(unrelated)}, [&](SaveContext &) {
                write(unrelated, "after");
                return ChangeOutcome::failure("something else refused");
            }),
        };
        const std::string dbBefore = read(dbPath);
        const fs::path walPath = pathFromUtf8(pathToUtf8(dbPath) + "-wal");
        std::error_code walEc;
        const bool walBefore = fs::exists(walPath, walEc);
        const std::string walBytesBefore = walBefore ? read(walPath) : std::string();
        auto result = runSaveLoop(changes, ctx);
        // The reader goes before anything opens the database again: the save
        // put the database and its log back under it, and a connection that
        // still maps the old shared-memory index would read the new files
        // through it. Nothing holds a stick's database open across a save
        // but this test's reader, which is here for the fold above.
        holdOpen.reset();
        reader.reset();
        assert(result.appliedIds.isEmpty() && result.rolledBack);
        assert(read(unrelated) == "before");
        assert(read(dbPath) == dbBefore && "the database is as it was before the save");
        assert(fs::exists(walPath, walEc) == walBefore && "and so is its log");
        assert(!walBefore || read(walPath) == walBytesBefore);

        // The rollback looked at the database this save WROTE, not at what
        // the failing change protected, and said what it found. Without that
        // the log is silent and a's rows sit in a -wal while the summary
        // reports them applied.
        std::error_code ec;
        const fs::path stickLog = stick / "Seabass" / "seabass.log";
        assert(fs::exists(stickLog, ec) && "the save logs to the stick");
        const std::string logText = read(stickLog);
        // The fold's own line, not "write-ahead log": the move-aside and
        // could-not-tell lines say that too, and a regression into either
        // branch would still have passed.
        const bool folded = logText.find("after the rollback exportLibrary.db kept") != std::string::npos;
        if (!folded) {
            std::cerr << "case 5: the rollback did not report the fold:\n" << logText << "\n";
        }
        assert(folded && "the rollback measures the database the save wrote, whatever the failure touched");
        assert(cueCount(dbPath, 1) == 0 && "a's rows went back with the save");
        std::cout << "case 5 (a database an earlier change wrote goes back even when the failure is elsewhere) OK\n";
    }
#else
    std::cout << "case 5 SKIPPED (Windows cannot replace a database another reader holds open)\n";
#endif

    // 6. The database itself could not be put back. Folding then writes one
    //    generation's log over another's file and mixes them; leaving both
    //    alone keeps the state inert and recoverable. The fold must not run.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_failed_change_rollback_wal_stuck");
        const fs::path &stick = scratch.path;
        fs::path pioneer = stick / "PIONEER";
        fs::create_directories(pioneer / "rekordbox");
        const fs::path dbPath = pathFromUtf8(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneer)));
        makeWalFixture(dbPath);

        const std::vector<domain::CuePoint> cues = {
            domain::CuePoint{domain::CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", ""},
        };
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, pathToQString(pioneer), {});
        // Set from inside change "b" once it knows whether the sabotage
        // below actually took: a Windows-only sharing violation the rest
        // of this case's own assertions have to be skipped for, not
        // something to find out about from an unrelated assert() lower
        // down.
        bool sabotaged = false;
        // Kept apart from `sabotaged`: only a platform refusing the removal
        // may skip this case. Change "a" failing, so that "b" never ran,
        // or the sabotage missing for any other reason, is a failure.
        bool bRan = false;
        bool removalRefused = false;
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<ScriptedChange>("a", std::vector<std::string>{pathToUtf8(dbPath)}, [&](SaveContext &c) {
                sharedOneLibraryWriter(c, pathToUtf8(pioneer)).writeCuesForPath(pathToUtf8(stick / "Contents" / "One.mp3"), cues);
                return ChangeOutcome::success();
            }),
            std::make_shared<ScriptedChange>("b", std::vector<std::string>{pathToUtf8(dbPath)}, [&](SaveContext &c) {
                sharedOneLibraryWriter(c, pathToUtf8(pioneer)).writeCuesForPath(pathToUtf8(stick / "Contents" / "Two.mp3"), cues);
                // Only the database's put-back must fail -- its -wal has to go
                // back fine, so the stick ends up with an old log beside a
                // database of another generation. A non-empty directory where
                // the file was makes the rename onto it fail, and nothing else.
                // (A read-only directory fails both, which leaves a pair that
                // is still self-consistent and proves nothing.)
                //
                // This case's own header names the precondition: "a WAL
                // database whose writer is still open" -- sharedOneLibraryWriter
                // above is that writer, and it is still holding dbPath open
                // right here. POSIX lets you unlink a file out from under an
                // open handle (the old inode lives on until the last close);
                // Windows does not, unless that handle was opened with
                // FILE_SHARE_DELETE, so fs::remove() below fails outright
                // with ERROR_SHARING_VIOLATION on this platform -- confirmed
                // directly -- and dbPath is still the same ordinary file
                // afterwards, never a directory at all.
                bRan = true;
                std::error_code ec;
                fs::remove(dbPath, ec);
                removalRefused = static_cast<bool>(ec);
                fs::create_directory(dbPath, ec);
                write(dbPath / "occupied", "x");
                sabotaged = fs::is_directory(dbPath, ec) && fs::exists(dbPath / "occupied", ec);
                return ChangeOutcome::failure("Device Library Plus refused the next write");
            }),
        };
        // Flushed once the log is aside (#542).
        const fs::path asideLog = pathFromUtf8(pathToUtf8(dbPath) + "-wal.seabass-stale");
        bool flushedAside = false;
        seabass::infrastructure::setDirectorySyncFailureForTests([&](const std::string &folder) {
            std::error_code lookEc;
            flushedAside = flushedAside || (pathFromUtf8(folder) == asideLog.parent_path() && fs::exists(asideLog, lookEc));
            return std::error_code();
        });
        auto result = runSaveLoop(changes, ctx);
        seabass::infrastructure::setDirectorySyncFailureForTests({});
        assert(bRan && "change b never ran, so nothing in this case was checked");
        assert((sabotaged || removalRefused) && "the sabotage failed for a reason other than the platform refusing it");
        if (!sabotaged) {
            std::cout << "case 6 SKIPPED (this filesystem would not let the database be replaced by a "
                         "directory while its writer still had it open, so the put-back failure this "
                         "case exists to check for could not be constructed)\n";
        } else {
            std::error_code ec;
            assert(!result.error.isEmpty());
            // The asymmetry this case exists for really happened.
            assert(fs::is_directory(dbPath, ec) && "the database did not go back");
            // Not folded: the log and the database are from different
            // generations, and checkpointing one into the other mixes them.
            // Asserted, not printed: the stick's own log is where the skip is
            // observable, and a fold that quietly did nothing would look the
            // same as one that was correctly skipped.
            const fs::path stickLog = stick / "Seabass" / "seabass.log";
            assert(fs::exists(stickLog, ec) && "the save logs to the stick");
            const std::string logText = read(stickLog);
            // Out of SQLite's reach, not merely unfolded: a live -wal beside the
            // wrong generation is replayed into it on the next open.
            const fs::path wal = pathFromUtf8(pathToUtf8(dbPath) + "-wal");
            const fs::path stale = pathFromUtf8(pathToUtf8(dbPath) + "-wal.seabass-stale");
            if (fs::exists(wal, ec) || !fs::exists(stale, ec)) {
                std::cerr << "case 6: wal live=" << fs::exists(wal, ec) << " stale=" << fs::exists(stale, ec)
                          << "\n" << logText << "\n";
            }
            assert(!fs::exists(wal, ec) && "no live log is left beside a database of another generation");
            assert(fs::exists(stale, ec) && "the log is kept, renamed, not destroyed");
            assert(flushedAside && "and flushed under that name");
            assert(logText.find("aside as .seabass-stale") != std::string::npos
                   && "the stick log says what was moved");
            std::cout << "case 6 (a database that could not be put back is left unfolded) OK\n";
        }
    }

    // 7. A file the failed change created whose existence the rollback
    //    cannot establish. fs::exists() answers EIO on a dying stick, a
    //    Windows sharing violation and an unsearchable parent directory
    //    the same way it answers "no": false, with an error code set.
    //    Read as a no, the file is counted as already gone -- the
    //    rollback removes nothing, reports nothing, and says it is
    //    complete while the file the change created is still there.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_failed_change_rollback_blind");
        const fs::path &stick = scratch.path;
        const fs::path pdb = stick / "PIONEER" / "rekordbox" / "export.pdb";
        const fs::path locked = stick / "Seabass" / "staging";
        const fs::path created = locked / "pending-deletions.jsonl";
        write(pdb, "pdb-original");

        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, pathToQString(stick / "PIONEER"), {});
        bool bRan = false;
        bool blinded = false;
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<ScriptedChange>("a", std::vector<std::string>{pathToUtf8(pdb)}, [&](SaveContext &) {
                write(pdb, "pdb-from-a");
                return ChangeOutcome::success();
            }),
            std::make_shared<ScriptedChange>("b", std::vector<std::string>{pathToUtf8(pdb)}, [&](SaveContext &c) {
                bRan = true;
                write(pdb, "pdb-from-b");
                c.protectForThisChange(pathToUtf8(created));
                write(created, "line from b\n");
                // Take away the right to search the directory the file is
                // in: the file is untouched, only the answer about it is.
                std::error_code ec;
                fs::permissions(locked, fs::perms::none, ec);
                const bool answered = fs::exists(created, ec);
                blinded = !answered && static_cast<bool>(ec);
                return ChangeOutcome::failure("the second catalog refused");
            }),
        };
        auto result = runSaveLoop(changes, ctx);
        std::error_code ec;
        fs::permissions(locked, fs::perms::owner_all, ec);
        assert(bRan && "change b never ran, so nothing in this case was checked");
        if (!blinded) {
            // Running as root, or on a platform where directory
            // permissions do not gate a stat: the state this case exists
            // to check for could not be constructed.
            std::cout << "case 7 SKIPPED (this platform still answered whether a file in an unsearchable "
                         "directory exists, so the blind rollback could not be constructed)\n";
        } else {
            assert(read(pdb) == "pdb-original" && "the rest of the rollback still ran, the save's included");
            assert(!result.rolledBack && !result.backups.empty()
                   && "a save that could not go back whole keeps its backup for Undo");
            assert(fs::exists(created, ec) && "the file really was left behind");
            // Said out loud, in the save's own error and in the stick's
            // log: a rollback that could not tell is not a rollback that
            // succeeded, and the backup is what to go back to.
            assert(result.error.contains("putting the stick back as it was before this save failed")
                   && "the save says the rollback failed");
            if (!result.error.contains("could not tell whether")) {
                std::cerr << "case 7: " << result.error.toStdString() << "\n";
            }
            assert(result.error.contains("could not tell whether") && "and says it is because it could not tell");
            const std::string logText = read(stick / "Seabass" / "seabass.log");
            assert(logText.find("putting back what the failed change had written FAILED") != std::string::npos
                   && "the stick's log says so too");
            assert(logText.find("put back 2 file(s)") == std::string::npos
                   && "and never claims it put the file back");
            std::cout << "case 7 (a rollback that cannot tell whether a file is there says so) OK\n";
        }
    }

    // 8. What the save's own backup is for, and when it is not for
    //    anything. A save takes a backup before it writes; if it then
    //    writes nothing and puts everything back, that backup is a copy
    //    of a stick that never changed. Round 5 found one on a stick too
    //    full for the save to proceed: a complete record, backup.zip and
    //    manifest, taking the space the save had just been refused for.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_failed_change_rollback_records");
        const fs::path &stick = scratch.path;
        const fs::path pdb = stick / "PIONEER" / "rekordbox" / "export.pdb";
        const fs::path records = stick / "Seabass" / "backups";
        const auto recordsNow = [&] {
            int n = 0;
            std::error_code ec;
            for (const auto &entry : fs::directory_iterator(records, ec)) {
                if (entry.is_directory()) {
                    ++n;
                }
            }
            return n;
        };

        {
            write(pdb, "pdb-original");
            CancellationToken token;
            SaveContext ctx(token, noProgress, {}, pathToQString(stick / "PIONEER"), {});
            // Counted from INSIDE the change, which runs after the save
            // has taken its backup: without this, the case passes just as
            // happily against a save that never backed anything up, since
            // "no records afterwards" is true either way. That is the
            // agreeable-counter shape this round kept meeting.
            int recordsDuringTheSave = -1;
            std::vector<std::shared_ptr<PendingChange>> changes = {
                std::make_shared<ScriptedChange>("only", std::vector<std::string>{pathToUtf8(pdb)}, [&](SaveContext &) {
                    recordsDuringTheSave = recordsNow();
                    write(pdb, "pdb-from-the-change");
                    return ChangeOutcome::failure("the catalog refused");
                }),
            };
            auto result = runSaveLoop(changes, ctx);
            assert(recordsDuringTheSave == 1 && "the save did take its backup before writing");
            assert(result.appliedIds.isEmpty() && "nothing applied, which is the case this is about");
            assert(read(pdb) == "pdb-original" && "and the file went back");
            assert(recordsNow() == 0 && "the backup of a stick that never changed does not stay");
            assert(result.backups.empty() && "and the save does not offer it as something to undo from");
            std::cout << "case 8 (a save that wrote nothing keeps no backup of it) OK\n";
        }

        {
            // A change that applied, followed by one that failed: the save
            // goes back whole, so the first change's write goes back too,
            // and its backup is then a copy of a stick that never changed.
            write(pdb, "pdb-original");
            CancellationToken token;
            SaveContext ctx(token, noProgress, {}, pathToQString(stick / "PIONEER"), {});
            int recordsDuringTheSave = -1;
            std::vector<std::shared_ptr<PendingChange>> changes = {
                std::make_shared<ScriptedChange>("a", std::vector<std::string>{pathToUtf8(pdb)}, [&](SaveContext &) {
                    write(pdb, "pdb-from-a");
                    return ChangeOutcome::success();
                }),
                std::make_shared<ScriptedChange>("b", std::vector<std::string>{pathToUtf8(pdb)}, [&](SaveContext &) {
                    recordsDuringTheSave = recordsNow();
                    write(pdb, "pdb-from-b");
                    return ChangeOutcome::failure("the second catalog refused");
                }),
            };
            auto result = runSaveLoop(changes, ctx);
            assert(recordsDuringTheSave == 1 && "the save did take its backup before writing");
            assert(result.appliedIds.isEmpty() && result.rolledBack);
            assert(read(pdb) == "pdb-original" && "a's write went back with b's");
            assert(recordsNow() == 0 && "so the backup of it does not stay");
            assert(result.backups.empty());
            std::cout << "case 8b (a change that applied goes back with the one that failed) OK\n";
        }

        {
            // The other half, and the more important one: a save that
            // stopped on request keeps what landed, and a change that
            // landed needs its backup, because that backup is the way
            // back from it. Undo lives on exactly this.
            write(pdb, "pdb-original");
            CancellationToken token;
            SaveContext ctx(token, noProgress, {}, pathToQString(stick / "PIONEER"), {});
            std::vector<std::shared_ptr<PendingChange>> changes = {
                std::make_shared<ScriptedChange>("a", std::vector<std::string>{pathToUtf8(pdb)}, [&](SaveContext &c) {
                    write(pdb, "pdb-from-a");
                    const_cast<CancellationToken &>(c.cancel()).cancel();
                    return ChangeOutcome::success();
                }),
                std::make_shared<ScriptedChange>("b", std::vector<std::string>{pathToUtf8(pdb)}, [&](SaveContext &) {
                    write(pdb, "pdb-from-b");
                    return ChangeOutcome::success();
                }),
            };
            auto result = runSaveLoop(changes, ctx);
            assert(result.cancelled && !result.rolledBack);
            assert(result.appliedIds == QStringList{"a"});
            assert(read(pdb) == "pdb-from-a" && "a cancel keeps what landed whole");
            assert(recordsNow() > 0 && "a save that applied something keeps the backup to undo from");
            assert(!result.backups.empty() && "and offers it");
            std::cout << "case 8c (a cancelled save keeps what landed, and its backup) OK\n";
        }
    }

    {
        // Case 9: a change that redirects a write and then protects
        // another file must not have its checkpoints overwrite each
        // other.
        //
        // protectForThisChange() named each copy after m_checkpoints
        // .size(), and redirectWrites() ERASES from that vector and
        // deletes the copy. So the next protect reused a name still in
        // use, copy_file(overwrite_existing) wrote over another
        // checkpoint's saved bytes, and the rollback then restored one
        // file's contents onto a different file -- reporting success.
        //
        // Three protects and one redirect are enough: A gets copy "0",
        // B gets "1", the redirect erases A and drops size() to 1, and
        // protecting C writes copy "1" over B's.
        //
        // Reproduction designed by the session that found it. Two points
        // of its design kept deliberately: it drives redirectWrites()
        // directly rather than through FormatWriteSession, so it does
        // not break when that class changes; and it asserts BOTH files,
        // because fileC restoring correctly is what shows the rollback
        // ran at all -- without it, a rollback that simply never
        // happened would look the same as the bug.
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_failed_change_rollback_collide");
        const fs::path &stick = scratch.path;
        const fs::path fileA = stick / "PIONEER" / "a.DAT";
        const fs::path fileB = stick / "PIONEER" / "b.DAT";
        const fs::path fileC = stick / "PIONEER" / "c.DAT";
        write(fileA, "A-original");
        write(fileB, "B-original");
        write(fileC, "C-original");

        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, pathToQString(stick / "PIONEER"), {});
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<ScriptedChange>(
                "collide", std::vector<std::string>{pathToUtf8(fileA), pathToUtf8(fileB)}, [&](SaveContext &inner) {
                    const fs::path scratch = stick / "scratch-a.DAT";
                    write(scratch, "A-scratch");
                    inner.redirectWrites(pathToUtf8(fileA), pathToUtf8(scratch));
                    inner.protectForThisChange(pathToUtf8(fileC));
                    write(fileC, "C-written");
                    write(fileB, "B-written");
                    return ChangeOutcome::failure("and then it failed");
                }),
        };
        auto result = runSaveLoop(changes, ctx);
        assert(result.appliedIds.isEmpty());

        assert(read(fileC) == "C-original" && "the rollback ran and put the third file back");
        assert(read(fileB) == "B-original"
               && "and the second file is NOT restored from the third file's copy");
        std::cout << "case 9 (a redirect does not make two checkpoints share a name) OK\n";
    }

    // 10. Every change landed and a commit at the end did not. The writes
    //     the changes made straight onto the stick go back with it, or the
    //     formats would disagree by exactly that commit.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_failed_change_rollback_commit");
        const fs::path &stick = scratch.path;
        const fs::path pdb = stick / "PIONEER" / "rekordbox" / "export.pdb";
        const fs::path anlz = stick / "PIONEER" / "USBANLZ" / "P001" / "ANLZ0000.EXT";
        write(pdb, "pdb-original");
        write(anlz, "anlz-original");
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, pathToQString(stick / "PIONEER"), {});
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<ScriptedChange>("a", std::vector<std::string>{pathToUtf8(anlz)}, [&](SaveContext &) {
                write(anlz, "anlz-from-a");
                return ChangeOutcome::success();
            }),
            std::make_shared<ScriptedChange>("b", std::vector<std::string>{pathToUtf8(pdb)}, [&](SaveContext &c) {
                write(pdb, "pdb-from-b");
                c.onFinish([](bool) { throw std::runtime_error("the stick refused the commit"); });
                return ChangeOutcome::success();
            }),
        };
        auto result = runSaveLoop(changes, ctx);
        assert(result.appliedIds.isEmpty() && result.rolledBack);
        assert(result.error == "the stick refused the commit");
        assert(read(anlz) == "anlz-original" && read(pdb) == "pdb-original");
        std::cout << "case 10 (a commit that fails sends the whole save back) OK\n";
    }

    // 11. One commit landed and the next did not. The file the first one
    //     replaced goes back from the copy its change took before the save
    //     wrote it, which a redirect to a scratch copy used to delete.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_failed_change_rollback_two_commits");
        const fs::path &stick = scratch.path;
        const fs::path engineLibrary = stick / "Engine Library";
        const fs::path mdb = engineLibrary / "Database2" / "m.db";
        const fs::path pdb = stick / "PIONEER" / "rekordbox" / "export.pdb";
        write(mdb, std::string(1 << 20, 'o'));
        write(pdb, "pdb-original");
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, pathToQString(stick / "PIONEER"), pathToQString(engineLibrary));
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<ScriptedChange>("engine", std::vector<std::string>{pathToUtf8(mdb)}, [&](SaveContext &c) {
                FormatWriteSession &session =
                    sharedFormatWriteSession(c, "engine", pathToUtf8(engineLibrary), 100000, "rollback-test");
                assert(session.usesScratch());
                write(pathFromUtf8(session.writeRoot()) / "Database2" / "m.db", std::string(1 << 20, 'e'));
                session.noteItemApplied();
                return ChangeOutcome::success();
            }),
            // Registered after the session's own hook, so it runs after the
            // Engine copy has been committed onto the stick.
            std::make_shared<ScriptedChange>("rekordbox", std::vector<std::string>{pathToUtf8(pdb)}, [&](SaveContext &c) {
                write(pdb, "pdb-from-the-change");
                c.onFinish([](bool) { throw std::runtime_error("the rekordbox commit did not land"); });
                return ChangeOutcome::success();
            }),
        };
        auto result = runSaveLoop(changes, ctx);
        const std::string log = read(stick / "Seabass" / "seabass.log");
        assert(log.find("committed the engine scratch copy") != std::string::npos
               && "the Engine commit did land, which is the case this is about");
        assert(result.appliedIds.isEmpty() && result.rolledBack);
        assert(read(mdb) == std::string(1 << 20, 'o') && "and the database it replaced is back");
        assert(read(pdb) == "pdb-original");
        std::cout << "case 11 (a commit that landed goes back when the next one fails) OK\n";
    }

    // 11b. Case 11 the other way round: the commit that fails runs first.
    //      The Engine copy behind it is then never written to the stick at
    //      all, rather than written and put back again.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_failed_change_rollback_first_commit");
        const fs::path &stick = scratch.path;
        const fs::path engineLibrary = stick / "Engine Library";
        const fs::path mdb = engineLibrary / "Database2" / "m.db";
        const fs::path pdb = stick / "PIONEER" / "rekordbox" / "export.pdb";
        write(mdb, std::string(1 << 20, 'o'));
        write(pdb, "pdb-original");
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, pathToQString(stick / "PIONEER"), pathToQString(engineLibrary));
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<ScriptedChange>("rekordbox", std::vector<std::string>{pathToUtf8(pdb)}, [&](SaveContext &c) {
                write(pdb, "pdb-from-the-change");
                c.onFinish([](bool) { throw std::runtime_error("the rekordbox commit did not land"); });
                return ChangeOutcome::success();
            }),
            std::make_shared<ScriptedChange>("engine", std::vector<std::string>{pathToUtf8(mdb)}, [&](SaveContext &c) {
                FormatWriteSession &session =
                    sharedFormatWriteSession(c, "engine", pathToUtf8(engineLibrary), 100000, "rollback-test");
                assert(session.usesScratch());
                write(pathFromUtf8(session.writeRoot()) / "Database2" / "m.db", std::string(1 << 20, 'e'));
                session.noteItemApplied();
                return ChangeOutcome::success();
            }),
        };
        auto result = runSaveLoop(changes, ctx);
        const std::string log = read(stick / "Seabass" / "seabass.log");
        assert(log.find("committed the engine scratch copy") == std::string::npos
               && "the Engine copy is not written onto a save that has already failed");
        assert(log.find("discarding the engine scratch copy") != std::string::npos);
        assert(result.appliedIds.isEmpty() && result.rolledBack);
        assert(read(mdb) == std::string(1 << 20, 'o'));
        assert(read(pdb) == "pdb-original");
        std::cout << "case 11b (a failed commit stops the commits after it) OK\n";
    }

#if !defined(_WIN32)
    // 12. The rollback itself cannot finish: the folder the file sits in
    //     will not take it back. Then the save's backup is the way back, so
    //     it stays, the save offers it for Undo, and the error says so.
    if (::geteuid() != 0) {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_failed_change_rollback_stuck");
        const fs::path &stick = scratch.path;
        const fs::path anlzDir = stick / "PIONEER" / "USBANLZ" / "P001";
        const fs::path anlz = anlzDir / "ANLZ0000.EXT";
        write(anlz, "anlz-original");
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, pathToQString(stick / "PIONEER"), {});
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<ScriptedChange>("a", std::vector<std::string>{pathToUtf8(anlz)}, [&](SaveContext &) {
                write(anlz, "anlz-from-a");
                return ChangeOutcome::success();
            }),
            std::make_shared<ScriptedChange>("b", std::vector<std::string>{}, [&](SaveContext &) {
                fs::permissions(anlzDir, fs::perms::owner_read | fs::perms::owner_exec);
                return ChangeOutcome::failure("the second catalog refused");
            }),
        };
        auto result = runSaveLoop(changes, ctx);
        fs::permissions(anlzDir, fs::perms::owner_all);
        assert(!result.rolledBack && result.appliedIds.isEmpty());
        assert(read(anlz) == "anlz-from-a" && "the case: the write could not be put back");
        assert(result.error.contains(QStringLiteral("Undo Last Save")) && "the error says where the way back is");
        assert(!result.backups.empty() && "and the backup it means is kept and offered");
        std::cout << "case 12 (a rollback that cannot finish keeps the backup for Undo) OK\n";
    }
#endif

    // 13. A folder sits where a change declares a file (#141). It is not a
    //     file the save can copy and put back, and it is not one the change
    //     created, so a failed save must leave it, and whatever is in it,
    //     where it was. The change is refused before it writes.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_failed_change_rollback_folder");
        const fs::path &stick = scratch.path;
        const fs::path pdb = stick / "PIONEER" / "rekordbox" / "export.pdb";
        const fs::path emptyFolder = stick / "Contents" / "Track.mp3";
        const fs::path fullFolder = stick / "PIONEER" / "USBANLZ" / "P001" / "ANLZ0000.DAT";
        const fs::path inside = fullFolder / "keep.txt";
        write(pdb, "pdb-original");
        fs::create_directories(emptyFolder);
        write(inside, "inside");
        bool applied = false;
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, pathToQString(stick / "PIONEER"), {});
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<ScriptedChange>(
                "a", std::vector<std::string>{pathToUtf8(pdb), pathToUtf8(emptyFolder), pathToUtf8(fullFolder)},
                [&](SaveContext &) {
                    applied = true;
                    write(pdb, "pdb-from-a");
                    return ChangeOutcome::failure("the copy was refused");
                }),
        };
        auto result = runSaveLoop(changes, ctx);
        if (!result.error.contains(QStringLiteral("Track.mp3"))) {
            std::cerr << "error: " << result.error.toStdString() << "\n";
        }
        assert(result.appliedIds.isEmpty());
        assert(fs::is_directory(emptyFolder) && "the empty folder in the way is still there");
        assert(read(inside) == "inside" && "and so is the folder with a file in it");
        assert(read(pdb) == "pdb-original");
        assert(!applied && "refused before the change wrote anything");
        assert(result.error.contains(QStringLiteral("Track.mp3")) && "the error names the path in the way");
        std::cout << "case 13 (a folder at a declared path is refused and left alone) OK\n";
    }

    std::cout << "failed_change_rollback_test: all cases passed\n";
    // 14. Where cues were first goes back after the cues, wherever it was
    //     declared: m.db, protected first, would go back last.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_failed_change_rollback_origins");
        const fs::path &stick = scratch.path;
        const fs::path db = stick / "Engine Library" / "Database2" / "cues";
        const fs::path origins = stick / "Seabass" / "cue-origins" / "3f.txt";
        const fs::path anlz = stick / "PIONEER" / "USBANLZ" / "P001" / "ANLZ0000.EXT";
        const std::vector<fs::path> files{db, origins, anlz};
        std::vector<std::string> declared;
        for (const fs::path &file : files) {
            write(file, "original");
            declared.push_back(pathToUtf8(file));
        }
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, pathToQString(stick / "PIONEER"), {});
        std::vector<std::shared_ptr<PendingChange>> changes = {
            std::make_shared<ScriptedChange>("a", declared, [&](SaveContext &) {
                for (const fs::path &file : files) {
                    write(file, "moved");
                }
                return ChangeOutcome::failure("refused");
            }),
        };
        const auto result = runSaveLoop(changes, ctx);
        assert(result.rolledBack);
        for (const fs::path &file : files) {
            assert(read(file) == "original");
            assert(fs::last_write_time(file) <= fs::last_write_time(origins) && "the record goes back last");
        }
        std::cout << "case 14 (where cues were first goes back after the cues) OK\n";
    }

    // 15. A song's place, free before the save (#583): the rollback removes
    //     what this save put there, and leaves what another program did.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_failed_change_rollback_song");
        const fs::path &stick = scratch.path;
        write(stick / "PIONEER" / "here.txt", "a library folder");
        const fs::path song = stick / "Contents" / "Song.mp3";
        const auto put = [&](SaveContext &c, const std::string &bytes) {
            write(song, bytes);
            c.noteWrittenFile(pathToUtf8(song), infrastructure::hashing::toHex(infrastructure::hashing::Sha256::of(bytes)), {});
        };
        const auto save = [&](std::vector<std::shared_ptr<PendingChange>> changes) {
            CancellationToken token;
            SaveContext ctx(token, noProgress, {}, pathToQString(stick / "PIONEER"), {});
            return runSaveLoop(changes, ctx);
        };
        const auto run = [&](std::function<ChangeOutcome(SaveContext &)> what) {
            return save({std::make_shared<SongChange>("a", song, std::move(what))});
        };
        const auto check = [](bool ok, const char *what, const SaveLoopResult &result) {
            if (!ok) {
                std::cerr << "case 15, " << what << ": " << result.error.toStdString() << "\n";
            }
            assert(ok);
        };
        const QString theirs = QStringLiteral("The file Contents/Song.mp3 is not the copy Seabass made");

        auto result = run([&](SaveContext &c) {
            put(c, "Seabass's own");
            return ChangeOutcome::failure("refused");
        });
        check(result.rolledBack && !fs::exists(song) && !result.error.contains(theirs), "its own goes", result);

        result = run([&](SaveContext &c) {
            put(c, "Seabass's own");
            fs::last_write_time(song, fs::last_write_time(song) - std::chrono::hours(1));
            return ChangeOutcome::failure("refused");
        });
        check(result.rolledBack && !fs::exists(song), "its own under another time goes", result);

        result = run([&](SaveContext &) {
            write(song, "someone's");
            return ChangeOutcome::failure("refused");
        });
        check(result.rolledBack && fs::exists(song) && read(song) == "someone's", "another's stays", result);
        check(result.error.contains(theirs) && result.error.contains(QStringLiteral("press Save again")), "it is named", result);
        fs::remove(song);

        result = run([&](SaveContext &c) {
            put(c, "Seabass's own");
            write(song, "someone's");
            return ChangeOutcome::failure("refused");
        });
        check(result.rolledBack && fs::exists(song) && read(song) == "someone's" && result.error.contains(theirs),
              "another's over its own stays", result);
        fs::remove(song);

        // Cannot tell: not removed, and not told as gone back.
        result = run([&](SaveContext &c) {
            put(c, "Seabass's own");
            fs::remove(song);
            write(song / "inside.txt", "inside");
            return ChangeOutcome::failure("refused");
        });
        check(!result.rolledBack && read(song / "inside.txt") == "inside" && !result.error.contains(theirs),
              "what cannot be read is told", result);
        fs::remove_all(stick / "Seabass");
        fs::remove_all(song);

        // A save that finished without its song: Undo asks about the file
        // there, as about any other a program changed during the save.
        const std::string key = application::normalizedPathKey(pathToUtf8(song));
        result = run([&](SaveContext &) {
            write(song, "someone's");
            return ChangeOutcome::success();
        });
        check(result.error.isEmpty() && result.changedDuringSave.contains(key), "Undo is told", result);
        fs::remove(song);
        fs::remove_all(stick / "Seabass");

        result = run([&](SaveContext &c) {
            put(c, "Seabass's own");
            return ChangeOutcome::success();
        });
        check(result.error.isEmpty() && !result.changedDuringSave.contains(key) && !result.backups.empty(), "its own is its own",
              result);
        // Its Undo fails after the song went by hand and another came.
        fs::remove(song);
        const SaveLoopResult undone = save({std::make_shared<RestoreBackupsChange>(result.backups),
                                            std::make_shared<ScriptedChange>("b", std::vector<std::string>{}, [&](SaveContext &) {
                                                write(song, "someone's");
                                                return ChangeOutcome::failure("refused");
                                            })});
        check(undone.failedId == "b" && fs::exists(song) && read(song) == "someone's", "a failed undo leaves it", undone);
        check(undone.error.contains(theirs) && !undone.error.contains(QStringLiteral("press Save again")),
              "and names it", undone);
        fs::remove(song);
        fs::remove_all(stick / "Seabass");

        // What Carry On compares the stick with: the save's own song, under
        // whatever time, and nothing it would take for that. Read whole only
        // where the time moved at the same size, and once.
        const auto stampOf = [&](const SaveContext &c) -> std::string {
            const CarryOnStamps stamps = c.carryOnStamps();
            const std::string file = pathToUtf8(song);
            for (const auto &[path, stamp] : stamps.known) {
                if (path == file) {
                    return stamp.present ? "known" : "absent";
                }
            }
            return std::find(stamps.unknown.begin(), stamps.unknown.end(), file) != stamps.unknown.end() ? "unknown" : "none";
        };
        int wholeReads = 0;
        infrastructure::readStopsAtForTesting() = [&](const std::string &path) -> std::optional<std::size_t> {
            wholeReads += path == pathToUtf8(song) ? 1 : 0;
            return std::nullopt;
        };
        std::vector<std::string> seen;
        std::vector<int> reads;
        const auto look = [&](const SaveContext &c) {
            seen.push_back(stampOf(c));
            reads.push_back(wholeReads);
        };
        result = run([&](SaveContext &c) {
            write(song, "someone's");
            look(c);  // nothing of the save's there yet
            fs::remove(song);
            put(c, "Seabass's own");
            look(c);
            fs::last_write_time(song, fs::last_write_time(song) - std::chrono::hours(1));
            look(c);
            look(c);  // the answer is kept
            write(song, "of another size");
            look(c);
            write(song, "another's own");  // as long as Seabass's
            fs::last_write_time(song, fs::last_write_time(song) - std::chrono::hours(2));
            look(c);
            return ChangeOutcome::failure("refused");
        });
        infrastructure::readStopsAtForTesting() = nullptr;
        for (std::size_t i = 0; i < seen.size(); ++i) {
            std::cerr << "case 15, look " << i << ": " << seen[i] << ", " << reads[i] << " read(s)\n";
        }
        assert((seen == std::vector<std::string>{"unknown", "known", "known", "known", "unknown", "unknown"}));
        assert((reads == std::vector<int>{0, 0, 1, 1, 1, 2}));
        check(result.rolledBack && read(song) == "another's own" && wholeReads == 2, "the rollback reads nothing again", result);
        std::cout << "case 15 (a rollback removes this save's song, never another program's) OK\n";
    }

    return 0;
}
