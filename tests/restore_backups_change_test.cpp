// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Undo Last Save is all or nothing. A save makes one backup record per kind
// of change; if any record of that set is gone (seabass-cli --clean, or the
// space release), the undo must restore nothing and say which are missing,
// rather than restore the rest and report success.

#include <QString>
#include <QStringList>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

#include <sqlite3.h>

#include "application/path_key.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "gui/edit/changes/restore_backups_change.hpp"
#include "gui/edit/save_activity.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/cleanup/pending_deletion_manifest.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/file_holders.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "infrastructure/unreadable_for_testing.hpp"
#include "infrastructure/whole_file.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::gui;
using seabass::application::CancellationToken;
using seabass::infrastructure::backup::FilesystemBackupStore;
namespace fs = std::filesystem;

namespace
{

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

// Emptied when a case starts, removed when its block ends -- after the
// SaveContext, which keeps Seabass/seabass.log open (Windows will not
// remove an open file). See failed_change_rollback_test.
struct ScratchStick
{
    fs::path path;
    explicit ScratchStick(fs::path p) : path(std::move(p)) { fs::remove_all(path); }
    ~ScratchStick()
    {
        std::error_code ec;
        fs::remove_all(path, ec);
        if (ec) {
            std::cerr << "warning: could not remove " << seabass::pathToUtf8(path) << ": " << ec.message() << "\n";
        }
    }
    ScratchStick(const ScratchStick &) = delete;
    ScratchStick &operator=(const ScratchStick &) = delete;
};

// One save's worth of backups on a stick: export.pdb under one label and an
// analysis file under another, as a Library Health save that repairs one
// issue and deletes an orphan makes. Then both files change, as the save did.
struct SavedStick
{
    fs::path pioneer;
    fs::path pdb;
    fs::path anlz;
    std::vector<UndoableBackup> backups;
    std::string pdbRecord;
    std::string anlzRecord;

    explicit SavedStick(const fs::path &stick)
        : pioneer(stick / "PIONEER"),
          pdb(pioneer / "rekordbox" / "export.pdb"),
          anlz(pioneer / "USBANLZ" / "P001" / "ANLZ0000.EXT")
    {
        write(pdb, "pdb-before");
        write(anlz, "anlz-before");
        const fs::path backupDir = stick / "Seabass" / "backups";
        FilesystemBackupStore store(seabass::pathToUtf8(backupDir));
        pdbRecord = store.backup({seabass::pathToUtf8(pdb)}, "consistency-repair").id;
        anlzRecord = store.backup({seabass::pathToUtf8(anlz)}, "consistency-delete-orphan").id;
        backups = {{seabass::gui::pathToQString(backupDir), QString::fromStdString(pdbRecord)},
                   {seabass::gui::pathToQString(backupDir), QString::fromStdString(anlzRecord)}};
        write(pdb, "pdb-after");
        write(anlz, "anlz-after");
    }
};

SaveLoopResult runUndo(const fs::path &pioneer, const std::vector<UndoableBackup> &backups)
{
    CancellationToken token;
    auto &noProgress = application::NullProgressReporter::instance();
    SaveContext ctx(token, noProgress, {}, seabass::gui::pathToQString(pioneer), {});
    std::vector<std::shared_ptr<PendingChange>> changes = {std::make_shared<RestoreBackupsChange>(backups)};
    return runSaveLoop(changes, ctx);
}

SaveLoopResult runUndo(const SavedStick &saved)
{
    return runUndo(saved.pioneer, saved.backups);
}

// While it lives, `file` reads as on a bad sector: three bytes come, then
// none, for as long as it holds `damaged`. Written anew, it reads whole.
struct DamagedFile {
    DamagedFile(const fs::path &file, const std::string &damaged)
    {
        seabass::infrastructure::readStopsAtForTesting() =
            [name = seabass::pathToUtf8(file), file, damaged](const std::string &path) -> std::optional<std::size_t> {
            return path == name && read(file) == damaged ? std::optional<std::size_t>(3) : std::nullopt;
        };
    }
    ~DamagedFile()
    {
        seabass::infrastructure::readStopsAtForTesting() = nullptr;
    }
    DamagedFile(const DamagedFile &) = delete;
    DamagedFile &operator=(const DamagedFile &) = delete;
};

// Times as FAT keeps them, in steps of two seconds.
struct FatTimes {
    FatTimes()
    {
        seabass::infrastructure::fileTimeHooksForTesting() = {
            [](const fs::path &, fs::file_time_type real) {
                return fs::file_time_type(real.time_since_epoch() - real.time_since_epoch() % std::chrono::seconds(2));
            },
            [] { return fs::file_time_type::clock::now(); }};
    }
    ~FatTimes() { seabass::infrastructure::fileTimeHooksForTesting() = {}; }
    FatTimes(const FatTimes &) = delete;
    FatTimes &operator=(const FatTimes &) = delete;
};

// `undo`, and `at` run on its own thread, once, when it says a status that
// begins with `status`.
SaveLoopResult runUndoAnd(const fs::path &pioneer, const std::shared_ptr<RestoreBackupsChange> &undo, const QString &status,
                          std::function<void()> at)
{
    CancellationToken token;
    SaveContext ctx(token, application::NullProgressReporter::instance(), [&](const QString &text) {
        if (at && text.startsWith(status)) {
            std::exchange(at, {})();
        }
    }, seabass::gui::pathToQString(pioneer), {});
    const SaveLoopResult result = runSaveLoop({undo}, ctx);
    if (at) {
        std::cerr << "FAILED: the undo never said: " << status.toStdString() << ": " << result.error.toStdString() << std::endl;
        std::exit(1);
    }
    return result;
}

// What an undo copied aside before it wrote: the files of every record it
// made, by the file names they hold.
std::vector<std::string> keptBeforeTheUndo(const fs::path &stick)
{
    std::vector<std::string> names;
    FilesystemBackupStore store(seabass::pathToUtf8(stick / "Seabass" / "backups"));
    for (const auto &record : store.list()) {
        if (record.label == "pre-restore") {
            for (const std::string &file : record.filePaths) {
                names.push_back(seabass::pathToUtf8(seabass::pathFromUtf8(file).filename()));
            }
        }
    }
    return names;
}

// A save's two backups, the later one of an m.db that is damaged by now, so
// it has no copy to go back to once the undo has replaced it (#428).
struct DamagedDbStick
{
    SavedStick saved;
    fs::path db;
    fs::path backupDir;
    std::vector<UndoableBackup> backups;  // export.pdb's, then m.db's
    std::unique_ptr<DamagedFile> damaged;

    explicit DamagedDbStick(const fs::path &stick)
        : saved(stick), db(stick / "Engine Library" / "Database2" / "m.db"), backupDir(stick / "Seabass" / "backups")
    {
        write(db, "db-before");
        const std::string id = FilesystemBackupStore(seabass::pathToUtf8(backupDir)).backup({seabass::pathToUtf8(db)}, "engine-save").id;
        write(db, "db-after");
        backups = {saved.backups.front(), {seabass::gui::pathToQString(backupDir), QString::fromStdString(id)}};
        damaged = std::make_unique<DamagedFile>(db, "db-after");
    }
    bool untouched(const fs::path &stick) const
    {
        return read(db) == "db-after" && read(saved.pdb) == "pdb-after" && keptBeforeTheUndo(stick).empty();
    }
};

// Windows names Engine DJ as the program that has `file` open (#520), while
// `open` says so, where given.
void heldByEngineDj(const fs::path &file, const std::atomic<bool> *open = nullptr)
{
    seabass::infrastructure::whoHasOpenForTesting() =
        [file, open](const std::string &path) -> std::optional<seabass::infrastructure::FileHolders> {
        if ((open && !*open) || pathFromUtf8(path) != file) {
            return std::nullopt;
        }
        return seabass::infrastructure::FileHolders{seabass::infrastructure::FileHolders::Answer::Others, {{4242, "Engine DJ"}}};
    };
}

}  // namespace

int main()
{
    // 0. What to do is taken out whatever the program is called, also with
    //    a dot in its name (#520).
    for (const std::string name : {"Engine DJ", "Tool 1.2", "another program"}) {
        QString error = QStringLiteral("Undo Last Save stopped: m.db is open.") + RestoreBackupsChange::closeProgram(name) + QStringLiteral(" More.");
        RestoreBackupsChange::removeCloseProgram(error);
        if (error != QStringLiteral("Undo Last Save stopped: m.db is open. More.")) {
            std::cerr << "FAILED: case 0, " << name << ": " << error.toStdString() << std::endl;
            return 1;
        }
    }
    std::cout << "case 0 (what to do is taken out for any program name) OK\n";

    // 1. Every record there: both files come back.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_restore_backups_whole");
        const SavedStick saved(scratch.path);
        const SaveLoopResult result = runUndo(saved);
        assert(result.error.isEmpty());
        assert(result.appliedIds == QStringList{"undo:last-save"});
        assert(read(saved.pdb) == "pdb-before");
        assert(read(saved.anlz) == "anlz-before");
        std::cout << "case 1 (an undo with every backup there restores all of it) OK\n";
    }

    // 2. One record gone: nothing restored, not even the file whose backup
    //    is still there, and the error names the one that is missing.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_restore_backups_missing");
        const SavedStick saved(scratch.path);
        FilesystemBackupStore store(seabass::pathToUtf8(scratch.path / "Seabass" / "backups"));
        assert(store.remove(saved.pdbRecord));

        const SaveLoopResult result = runUndo(saved);
        assert(result.appliedIds.isEmpty());
        assert(result.failedId == "undo:last-save");
        assert(result.error.contains("no longer on the stick"));
        assert(result.error.contains(QString::fromStdString(saved.pdbRecord)));
        assert(!result.error.contains(QString::fromStdString(saved.anlzRecord)));
        assert(read(saved.pdb) == "pdb-after");
        assert(read(saved.anlz) == "anlz-after");  // its backup is there, and it still stays as it is
        std::cout << "case 2 (a missing backup stops the whole undo and is named) OK\n";
    }

    // 3. The files a Clean Up save put in Free Up Space come off the
    //    list with the undo that brings their rows back; an entry another
    //    save made stays.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_restore_backups_orphans");
        const SavedStick saved(scratch.path);
        using seabass::infrastructure::cleanup::PendingDeletion;
        using seabass::infrastructure::cleanup::PendingDeletionManifest;
        PendingDeletionManifest manifest(seabass::pathToUtf8(seabass::infrastructure::paths::stickPendingDeletions(scratch.path)));
        PendingDeletion ofThisSave;
        ofThisSave.format = "rekordbox";
        ofThisSave.filePath = seabass::pathToUtf8(scratch.path / "Contents" / "copy.mp3");
        ofThisSave.backupId = saved.pdbRecord;
        manifest.append(ofThisSave);
        PendingDeletion ofAnotherSave = ofThisSave;
        ofAnotherSave.filePath = seabass::pathToUtf8(scratch.path / "Contents" / "older.mp3");
        ofAnotherSave.backupId = "20260101T000000-duplicate-file-cleanup";
        manifest.append(ofAnotherSave);

        const SaveLoopResult result = runUndo(saved);
        assert(result.error.isEmpty());
        const auto left = manifest.list();
        assert(left.size() == 1);
        assert(left.front().filePath == ofAnotherSave.filePath);
        std::cout << "case 3 (undo takes its save's files back off Free Up Space) OK\n";
    }

    // 4. The list cannot be rewritten: the undo still stands, and says so.
    //    Refusing here would have the save loop roll the restore back out
    //    -- the library taken away again over a bookkeeping file, on the
    //    full or failing stick where getting it back mattered most.
#if !defined(_WIN32)
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_restore_backups_locked_list");
        const SavedStick saved(scratch.path);
        using seabass::infrastructure::cleanup::PendingDeletion;
        using seabass::infrastructure::cleanup::PendingDeletionManifest;
        const fs::path manifestPath = seabass::infrastructure::paths::stickPendingDeletions(scratch.path);
        PendingDeletionManifest manifest(seabass::pathToUtf8(manifestPath));
        PendingDeletion ofThisSave;
        ofThisSave.format = "rekordbox";
        ofThisSave.filePath = seabass::pathToUtf8(scratch.path / "Contents" / "copy.mp3");
        ofThisSave.backupId = saved.pdbRecord;
        manifest.append(ofThisSave);

        // The file and the folder, so neither a truncating write nor a
        // temp-and-rename can get through. See the manifest's own test.
        fs::permissions(manifestPath, fs::perms::owner_read, fs::perm_options::replace);
        fs::permissions(manifestPath.parent_path(), fs::perms::owner_read | fs::perms::owner_exec,
                        fs::perm_options::replace);
        const SaveLoopResult result = runUndo(saved);
        fs::permissions(manifestPath.parent_path(), fs::perms::owner_all, fs::perm_options::replace);
        fs::permissions(manifestPath, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace);

        if (::geteuid() != 0) {
            assert(result.error.isEmpty() && "a list that could not be rewritten must not undo the undo");
            assert(result.appliedIds == QStringList{"undo:last-save"});
            assert(read(saved.pdb) == "pdb-before" && "the library is back");
            assert(read(saved.anlz) == "anlz-before");
            assert(!result.warning.isEmpty() && "and the person is told what did not happen");
            assert(result.warning.contains(QStringLiteral("waiting to be deleted")));
            assert(manifest.list().size() == 1 && "the entry is still there, to be dropped by a later pass");
        }
        std::cout << "case 4 (a list that cannot be rewritten warns, and keeps the restore) OK\n";
    }
#endif

    // 5. A save of several steps, killed while the record was taking its
    //    third file (Round 12's F6): the first two steps had backed up
    //    their files and written them, the third append is torn in the
    //    middle of its data and the manifest is the one from before it.
    //    After the restart the undo puts both written files back, and the
    //    stick's log says the last addition was incomplete.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_restore_backups_torn_append");
        const fs::path pioneer = scratch.path / "PIONEER";
        const fs::path pdb = pioneer / "rekordbox" / "export.pdb";
        const fs::path db = scratch.path / "Engine Library" / "Database2" / "m.db";
        const fs::path third = pioneer / "USBANLZ" / "P001" / "ANLZ0000.EXT";
        const std::string pdbBefore = seabass::testing::incompressible(30000, 1);
        const std::string dbBefore = seabass::testing::incompressible(50000, 2);
        write(pdb, pdbBefore);
        write(db, dbBefore);
        write(third, seabass::testing::incompressible(40000, 3));
        std::vector<UndoableBackup> backups;
        std::string id;
        {
            CancellationToken token;
            auto &noProgress = application::NullProgressReporter::instance();
            SaveContext ctx(token, noProgress, {}, seabass::gui::pathToQString(pioneer), {});
            assert(ctx.backupOnce(seabass::pathToUtf8(pdb), "sync"));
            write(pdb, "pdb written by step 1");
            assert(ctx.backupOnce(seabass::pathToUtf8(db), "sync"));
            write(db, "m.db written by step 2");
            id = ctx.backupIdOf(seabass::pathToUtf8(db));
            assert(!id.empty() && ctx.backupIdOf(seabass::pathToUtf8(pdb)) == id && "one record for the save");
            backups = ctx.takeBackups();
        }
        const fs::path record = scratch.path / "Seabass" / "backups" / seabass::pathFromUtf8(id);
        const std::string archiveBefore = read(record / "backup.zip");
        const std::string manifestBefore = read(record / ".manifest");
        FilesystemBackupStore store(seabass::pathToUtf8(scratch.path / "Seabass" / "backups"));
        store.addToArchive(id, {seabass::pathToUtf8(third)});
        const std::string archiveAfter = read(record / "backup.zip");
        assert(archiveAfter.size() > archiveBefore.size() + 30000);
        // The kill: halfway into the third file's data, before its manifest.
        write(record / "backup.zip", archiveAfter.substr(0, archiveBefore.size() + 20000));
        write(record / ".manifest", manifestBefore);

        const SaveLoopResult result = runUndo(pioneer, backups);
        if (!result.error.isEmpty()) {
            std::cerr << result.error.toStdString() << "\n";
        }
        assert(result.error.isEmpty() && "the undo of a save whose last backup step was torn goes through");
        assert(read(pdb) == pdbBefore && "step 1's file is back");
        assert(read(db) == dbBefore && "step 2's file is back");
        const std::string log = read(scratch.path / "Seabass" / "seabass.log");
        assert(log.find("undo: the last addition to backup " + id + " was incomplete") != std::string::npos);
        std::cout << "case 5 (a save torn in its third backup step is undone, both written files back) OK\n";
    }

    // 6. The save this undo rolls back was killed after writeFileDurablyAtomic()
    //    had created its temporary beside an analysis file it was writing, and
    //    before the rename: one temp 0 bytes, one partly written, beside .2EX
    //    files the save was making (recorded absent, so the undo takes the
    //    files away but nothing consumes their temps). The undo removes both
    //    temps, puts the files it backed up back as they were, and leaves a
    //    temp beside an analysis file the save did not cover alone.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_restore_backups_stray_temp");
        SavedStick saved(scratch.path);
        const fs::path backupDir = scratch.path / "Seabass" / "backups";
        FilesystemBackupStore store(seabass::pathToUtf8(backupDir));
        // Two .2EX files the save was creating: they did not exist before, so
        // the record holds them as absent.
        const fs::path twoExA = saved.pioneer / "USBANLZ" / "P001" / "ANLZ0000.2EX";
        const fs::path twoExB = saved.pioneer / "USBANLZ" / "P002" / "ANLZ0000.2EX";
        const std::string madeRecord = store.backup({}, "analyse-again").id;
        store.recordAbsent(madeRecord, {seabass::pathToUtf8(twoExA), seabass::pathToUtf8(twoExB)});
        saved.backups.push_back({seabass::gui::pathToQString(backupDir), QString::fromStdString(madeRecord)});
        // The kill landed between each temp's creation and its rename.
        write(pathFromUtf8(seabass::pathToUtf8(twoExA) + ".tmp-seabass-write"), "");
        write(pathFromUtf8(seabass::pathToUtf8(twoExB) + ".tmp-seabass-write"), "half of the new file");
        // A temp beside an analysis file this save never covered is not this undo's.
        const fs::path notCovered = saved.pioneer / "USBANLZ" / "P003" / "ANLZ0000.EXT";
        write(notCovered, "not covered");
        write(pathFromUtf8(seabass::pathToUtf8(notCovered) + ".tmp-seabass-write"), "not this undo's");

        const SaveLoopResult result = runUndo(saved);
        assert(result.error.isEmpty());
        assert(result.appliedIds == QStringList{"undo:last-save"});
        assert(!fs::exists(pathFromUtf8(seabass::pathToUtf8(twoExA) + ".tmp-seabass-write"))
               && "the 0-byte leftover is gone");
        assert(!fs::exists(pathFromUtf8(seabass::pathToUtf8(twoExB) + ".tmp-seabass-write"))
               && "the partly written leftover is gone");
        assert(fs::exists(pathFromUtf8(seabass::pathToUtf8(notCovered) + ".tmp-seabass-write"))
               && "a leftover beside a file the save did not cover stays");
        assert(read(saved.anlz) == "anlz-before" && "the real analysis file is as the restore put it");
        assert(read(saved.pdb) == "pdb-before");
        assert(!fs::exists(twoExA) && !fs::exists(twoExB) && "the files the save made are taken away again");
        std::cout << "case 6 (an interrupted save's leftover temps beside its analysis files go with the undo) OK\n";
    }

    // 7. A leftover the undo cannot remove (here a folder in the temp's name,
    //    which removeEntry() cannot take): the undo still stands, and says so.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_restore_backups_stuck_temp");
        SavedStick saved(scratch.path);
        const fs::path backupDir = scratch.path / "Seabass" / "backups";
        FilesystemBackupStore store(seabass::pathToUtf8(backupDir));
        const fs::path twoEx = saved.pioneer / "USBANLZ" / "P001" / "ANLZ0000.2EX";
        const std::string madeRecord = store.backup({}, "analyse-again").id;
        store.recordAbsent(madeRecord, {seabass::pathToUtf8(twoEx)});
        saved.backups.push_back({seabass::gui::pathToQString(backupDir), QString::fromStdString(madeRecord)});
        // Not a file a remove can take: a folder with something in it.
        const fs::path stuck = pathFromUtf8(seabass::pathToUtf8(twoEx) + ".tmp-seabass-write");
        fs::create_directories(stuck);
        write(stuck / "held", "something is in the way");

        const SaveLoopResult result = runUndo(saved);
        assert(result.error.isEmpty() && "a leftover that cannot be removed must not fail the undo");
        assert(result.appliedIds == QStringList{"undo:last-save"});
        assert(read(saved.pdb) == "pdb-before" && "the library is back");
        assert(read(saved.anlz) == "anlz-before");
        assert(!result.warning.isEmpty() && "and the person is told what was left behind");
        assert(result.warning.contains(QStringLiteral("could not be removed")));
        assert(fs::exists(stuck) && "the stuck leftover is still there");
        std::cout << "case 7 (a leftover that cannot be removed warns, and keeps the restore) OK\n";
    }

    // 8. A save set a file that could not be read aside for a new one (#362),
    //    and its Undo fails after giving the old one its name back: in the
    //    same change (the next record of the undo is refused), or in a later
    //    one (the whole save goes back). Both files are as they were before
    //    the undo; the old one, the only one of its kind, is not written over.
    for (const bool laterChange : {false, true}) {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_restore_backups_aside");
        SavedStick saved(scratch.path);
        const fs::path backupDir = scratch.path / "Seabass" / "backups";
        FilesystemBackupStore store(seabass::pathToUtf8(backupDir));
        const fs::path dat = saved.pioneer / "USBANLZ" / "P001" / "ANLZ0000.DAT";
        const fs::path aside = fs::path(dat) += ".unreadable";
        const auto add = [&](const std::string &id) {
            saved.backups.push_back({seabass::gui::pathToQString(backupDir), QString::fromStdString(id)});
        };
        if (!laterChange) {
            // Restored after the one below: both ends there, so refused.
            const fs::path one = scratch.path / "Contents" / "one.mp3";
            const fs::path two = scratch.path / "Contents" / "two.mp3";
            write(one, "audio");
            write(two, "audio");
            const std::string refused = store.backup({}, "moved-files").id;
            store.recordMoved(refused, seabass::pathToUtf8(one), seabass::pathToUtf8(two), 5);
            add(refused);
        }
        const std::string id = store.backup({}, "analyse-again").id;
        store.recordMoved(id, seabass::pathToUtf8(dat), seabass::pathToUtf8(aside), 7);
        write(aside, "old one");
        store.recordAbsent(id, {seabass::pathToUtf8(dat)});
        write(dat, "the new one");
        add(id);

        CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), {}, seabass::gui::pathToQString(saved.pioneer), {});
        ctx.beginChange({});
        RestoreBackupsChange undo(saved.backups);
        const ChangeOutcome outcome = undo.apply(ctx);
        std::optional<QString> failure;
        if (laterChange) {
            assert(outcome.ok && read(dat) == "old one" && !fs::exists(aside));
            ctx.endChange();
            failure = ctx.rollBackSave();
        } else {
            assert(!outcome.ok);
            failure = ctx.rollBackChange();
            const auto saveFailure = ctx.rollBackSave();
            failure = failure ? failure : saveFailure;
        }
        if (failure || read(dat) != "the new one" || read(aside) != "old one") {
            std::cerr << "FAILED: a rolled-back undo of a file set aside, later change " << laterChange << ": \"" << read(dat)
                      << "\" and aside \"" << read(aside) << "\" " << (failure ? failure->toStdString() : "") << std::endl;
            return 1;
        }
    }
    std::cout << "case 8 (an undo that fails after a file set aside went back leaves both as they were) OK\n";

    // 9. A file this save made itself is not set aside: the rollback removes
    //    it, and what an earlier change of the save noted stays noted.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_set_aside_twice");
        const SavedStick saved(scratch.path);
        const fs::path dat = saved.pioneer / "USBANLZ" / "P001" / "ANLZ0000.DAT";
        const fs::path aside = fs::path(dat) += ".unreadable";
        write(aside, "from an earlier save");
        write(saved.anlz, "old one");
        CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), {}, seabass::gui::pathToQString(saved.pioneer), {});
        ctx.beginChange({});
        ctx.protectForThisChange(seabass::pathToUtf8(dat));
        write(dat, "made by change 1");
        const std::string first = ctx.setAside(seabass::pathToUtf8(saved.anlz), "test");
        write(saved.anlz, "made by change 1");
        ctx.endChange();
        ctx.beginChange({});
        int refused = 0;
        for (const fs::path &file : {dat, saved.anlz}) {
            try {
                ctx.setAside(seabass::pathToUtf8(file), "test");
            } catch (const std::exception &e) {
                refused += std::string(e.what()).find("Back up the stick") != std::string::npos ? 1 : 0;
            }
        }
        const auto changeFailure = ctx.rollBackChange();
        const auto saveFailure = ctx.rollBackSave();
        if (refused != 2 || changeFailure || saveFailure || fs::exists(dat) || read(saved.anlz) != "old one"
            || fs::exists(pathFromUtf8(first)) || read(aside) != "from an earlier save") {
            std::cerr << "FAILED: set aside twice in one save: refused " << refused << ", made file there " << fs::exists(dat)
                      << ", other \"" << read(saved.anlz) << "\"" << std::endl;
            return 1;
        }
    }
    std::cout << "case 9 (a file the save made itself is not set aside, and goes when the save does) OK\n";

    // 10. A file moved (#103) after an earlier change of the save wrote it:
    //     back under its name first, then its bytes of before the save.
    for (const bool moveFails : {false, true}) {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_written_then_moved");
        const SavedStick saved(scratch.path);
        const fs::path from = scratch.path / "Contents" / "from.mp3";
        const fs::path to = scratch.path / "Contents" / "to.mp3";
        write(from, "before");
        CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), {}, seabass::gui::pathToQString(saved.pioneer), {});
        ctx.beginChange({});
        ctx.protectForThisChange(seabass::pathToUtf8(from));
        write(from, "new tag");
        ctx.endChange();
        ctx.beginChange({});
        ctx.noteMoved(seabass::pathToUtf8(from), seabass::pathToUtf8(to), "test");
        fs::rename(from, to);
        std::optional<QString> failure;
        if (moveFails) {
            failure = ctx.rollBackChange();
            assert(read(from) == "new tag" && !fs::exists(to));
        } else {
            ctx.endChange();
        }
        const auto saveFailure = ctx.rollBackSave();
        if (failure || saveFailure || read(from) != "before" || fs::exists(to)) {
            std::cerr << "FAILED: written, then moved, move fails " << moveFails << ": \"" << read(from) << "\" "
                      << (saveFailure ? saveFailure->toStdString() : "") << std::endl;
            return 1;
        }
    }
    std::cout << "case 10 (a file written and then moved goes back to its place and its bytes) OK\n";

    // 11. An undone set-aside that cannot be undone back, since something has
    //     the other name by now: the old one stays under its own name, said,
    //     and the copy of the new one is not written over it.
    for (const bool wholeSave : {false, true}) {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_aside_name_taken");
        const SavedStick saved(scratch.path);
        const fs::path dat = saved.pioneer / "USBANLZ" / "P001" / "ANLZ0000.DAT";
        const fs::path aside = fs::path(dat) += ".unreadable";
        write(dat, "the new one");
        CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), {}, seabass::gui::pathToQString(saved.pioneer), {});
        ctx.beginChange({});
        ctx.protectForThisChange(seabass::pathToUtf8(dat));
        write(dat, "old one");
        ctx.noteMovedForRollback(seabass::pathToUtf8(aside), seabass::pathToUtf8(dat), 7);
        write(aside, "in the way");
        if (wholeSave) {
            ctx.endChange();
        }
        const auto failure = wholeSave ? ctx.rollBackSave() : ctx.rollBackChange();
        if (!failure || read(dat) != "old one" || read(aside) != "in the way") {
            std::cerr << "FAILED: a set-aside that stays undone, whole save " << wholeSave << ": \"" << read(dat) << "\" "
                      << (failure ? failure->toStdString() : "no error") << std::endl;
            return 1;
        }
    }
    std::cout << "case 11 (a file whose move cannot be undone is not written over) OK\n";

    // 12. The old file was deleted since: the new one stays, the rest goes
    //     back, and the person is told.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_aside_deleted");
        SavedStick saved(scratch.path);
        const fs::path backupDir = scratch.path / "Seabass" / "backups";
        FilesystemBackupStore store(seabass::pathToUtf8(backupDir));
        const fs::path dat = saved.pioneer / "USBANLZ" / "P001" / "ANLZ0000.DAT";
        const std::string id = store.backup({}, "analyse-again").id;
        store.recordMoved(id, seabass::pathToUtf8(dat), seabass::pathToUtf8(dat) + ".unreadable", 7);
        store.recordAbsent(id, {seabass::pathToUtf8(dat)});
        write(dat, "the new one");
        saved.backups.push_back({seabass::gui::pathToQString(backupDir), QString::fromStdString(id)});
        const SaveLoopResult result = runUndo(saved);
        const QString notes = result.notes.join(QLatin1Char(' '));
        if (!result.error.isEmpty() || read(dat) != "the new one" || read(saved.pdb) != "pdb-before"
            || !notes.contains(QStringLiteral("One analysis file stays as the last save made it"))) {
            std::cerr << "FAILED: an undo with the old file gone: \"" << read(dat) << "\" " << result.error.toStdString()
                      << " notes: " << notes.toStdString() << std::endl;
            return 1;
        }
    }
    std::cout << "case 12 (an undo whose set-aside file is gone keeps the new one and says so) OK\n";

    // 13. A file the undo replaces is damaged on the stick, so it cannot
    //     be copied aside first (#295). The undo puts both files back all
    //     the same, names the one it kept no copy of, and no record says
    //     it holds that file.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_damaged");
        const SavedStick saved(scratch.path);
        const DamagedFile damaged(saved.anlz, "anlz-after");
        const SaveLoopResult result = runUndo(saved);
        const QString notes = result.notes.join(QLatin1Char(' '));
        const std::vector<std::string> kept = keptBeforeTheUndo(scratch.path);
        if (!result.error.isEmpty() || read(saved.anlz) != "anlz-before" || read(saved.pdb) != "pdb-before" || !notes.contains(QStringLiteral("ANLZ0000.EXT"))
            || !notes.contains(QStringLiteral("damaged")) || kept != std::vector<std::string>{"export.pdb"}) {
            std::cerr << "FAILED: an undo over a damaged file: \"" << read(saved.anlz) << "\" \"" << read(saved.pdb) << "\" " << result.error.toStdString()
                      << " notes: " << notes.toStdString() << " kept " << kept.size() << std::endl;
            return 1;
        }
    }
    std::cout << "case 13 (an undo replaces a damaged file and names it) OK\n";

    // 13b. Its time is ahead of the clock as well (#585): its content cannot
    //      be asked for, and any write would give it another time.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_damaged_ahead");
        const SavedStick saved(scratch.path);
        const DamagedFile damaged(saved.anlz, "anlz-after");
        fs::last_write_time(saved.anlz, fs::file_time_type::clock::now() + std::chrono::hours(24));
        const SaveLoopResult result = runUndo(saved);
        if (!result.error.isEmpty() || read(saved.anlz) != "anlz-before" || read(saved.pdb) != "pdb-before") {
            std::cerr << "FAILED: case 13b, an undo over a damaged file with a time ahead: \"" << read(saved.anlz) << "\" \"" << read(saved.pdb)
                      << "\" " << result.error.toStdString() << std::endl;
            return 1;
        }
    }
    std::cout << "case 13b (an undo replaces a damaged file with a time ahead of the clock) OK\n";

    // 14. That undo fails at the next file (a folder has the name of the
    //     temporary it is written to). Going back, the damaged file was
    //     replaced already and has no copy to go back to: it stays as the
    //     undo put it, never emptied or removed as one that was not there,
    //     and the error says so.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_damaged_fails");
        const SavedStick saved(scratch.path);
        fs::create_directories(pathFromUtf8(seabass::pathToUtf8(saved.pdb) + ".tmp-seabass-write") / "in the way");
        const DamagedFile damaged(saved.anlz, "anlz-after");
        const SaveLoopResult result = runUndo(saved);
        if (result.failedId != "undo:last-save" || !fs::exists(saved.anlz) || read(saved.anlz) != "anlz-before" || read(saved.pdb) != "pdb-after"
            || result.rolledBack || !result.error.contains(QStringLiteral("ANLZ0000.EXT was damaged")) || result.error.contains(QStringLiteral(".,"))) {
            std::cerr << "FAILED: an undo over a damaged file that fails later: \"" << read(saved.anlz) << "\" \"" << read(saved.pdb) << "\" rolled back "
                      << result.rolledBack << " " << result.error.toStdString() << std::endl;
            return 1;
        }
    }
    std::cout << "case 14 (an undo that fails leaves a replaced damaged file in place) OK\n";

    // 15. It fails before it reaches the damaged file: that one is as it
    //     was, and the other goes back to what it was before the undo.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_damaged_untouched");
        const SavedStick saved(scratch.path);
        fs::create_directories(pathFromUtf8(seabass::pathToUtf8(saved.pdb) + ".tmp-seabass-write") / "in the way");
        const DamagedFile damaged(saved.pdb, "pdb-after");
        const SaveLoopResult result = runUndo(saved);
        if (result.failedId != "undo:last-save" || read(saved.anlz) != "anlz-after" || read(saved.pdb) != "pdb-after" || !result.rolledBack) {
            std::cerr << "FAILED: an undo that fails at a damaged file: \"" << read(saved.anlz) << "\" \"" << read(saved.pdb) << "\" rolled back "
                      << result.rolledBack << " " << result.error.toStdString() << std::endl;
            return 1;
        }
    }
    std::cout << "case 15 (an undo that fails at a damaged file leaves it as it was) OK\n";

    // 16. A file another program has open does not read either, and that is
    //     not damage: the undo is refused and writes nothing (#271).
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_held");
        const SavedStick saved(scratch.path);
        const DamagedFile damaged(saved.anlz, "anlz-after");
        const seabass::infrastructure::NeverWait noWait;
        seabass::infrastructure::fileIsUnreadableForTesting() = [name = seabass::pathToUtf8(saved.anlz)](const std::string &path) {
            return path == name;
        };
        const SaveLoopResult result = runUndo(saved);
        seabass::infrastructure::fileIsUnreadableForTesting() = nullptr;
        if (result.failedId != "undo:last-save" || read(saved.anlz) != "anlz-after" || read(saved.pdb) != "pdb-after"
            || !result.error.contains(QStringLiteral("ANLZ0000.EXT aside"))) {
            std::cerr << "FAILED: an undo over a file another program has open: \"" << read(saved.anlz) << "\" " << result.error.toStdString() << std::endl;
            return 1;
        }
    }
    std::cout << "case 16 (an undo is refused for a file another program has open) OK\n";

    // 16b. rekordbox on this computer saves to export.pdb after the undo
    //      looked at it and copied it, while the next file is copied (#491):
    //      its work stays, the undo is refused or, after a cut-off save, asks.
    for (const bool cutOff : {false, true}) {
        const ScratchStick scratch(seabass::testing::scratchRoot() / (cutOff ? "seabass_undo_late_asks" : "seabass_undo_late"));
        const SavedStick saved(scratch.path);
        const std::string pdb = seabass::pathToUtf8(saved.pdb);
        const std::string anlz = seabass::pathToUtf8(saved.anlz);
        seabass::gui::UndoFingerprints after;
        for (const std::string &file : {pdb, anlz}) {
            after[application::normalizedPathKey(file)] = seabass::infrastructure::undoFingerprintOf(seabass::pathFromUtf8(file));
        }
        auto undo = std::make_shared<RestoreBackupsChange>(saved.backups, after, QStringLiteral("USB Stick T"));
        if (cutOff) {
            undo->compareAfterCutOff({}, false);
        }
        // Both are looked at, then both copied: written as the copying is at
        // the second.
        int at = 0;
        seabass::infrastructure::fileIsUnreadableForTesting() = [&](const std::string &path) {
            if ((at == 0 && path == anlz) || (at == 1 && path == pdb)) {
                ++at;
            } else if (at == 2 && path == anlz) {
                ++at;
                write(saved.pdb, "pdb-theirs");
            }
            return false;
        };
        CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), {}, seabass::gui::pathToQString(saved.pioneer), {});
        const SaveLoopResult result = runSaveLoop({undo}, ctx);
        seabass::infrastructure::fileIsUnreadableForTesting() = nullptr;
        const QString wanted = cutOff ? QStringLiteral("Seabass can't tell whether this was changed: the rekordbox library")
                                      : QStringLiteral("the rekordbox library on USB Stick T has changed since that save");
        if (at != 3 || read(saved.pdb) != "pdb-theirs" || read(saved.anlz) != "anlz-after" || !result.error.contains(wanted)) {
            std::cerr << "FAILED: export.pdb written while the undo copied" << (cutOff ? ", after a cut-off save" : "") << ": step "
                      << at << " \"" << read(saved.pdb) << "\" \"" << read(saved.anlz) << "\" " << result.error.toStdString() << std::endl;
            return 1;
        }
    }
    std::cout << "case 16b (a library saved while the undo copies: refused, or asked about) OK\n";

    // 16c. It saves later still, once the undo has put its first file back
    //      (#500): its work stays, the undo stops, says which library, and
    //      takes back what it had put back. Also with a database, with one the
    //      save created, which the undo removes, and when the undo stops at
    //      another file before it comes to the library.
    for (const std::string which : {"pdb", "db", "created", "stops before"}) {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_later");
        const SavedStick saved(scratch.path);
        const fs::path backupDir = scratch.path / "Seabass" / "backups";
        fs::path library = saved.pdb;
        std::vector<UndoableBackup> backups = saved.backups;
        const fs::path second = scratch.path / "PIONEER" / "USBANLZ" / "P002" / "ANLZ0000.EXT";
        FilesystemBackupStore store(seabass::pathToUtf8(backupDir));
        const auto addRecord = [&](const fs::path &file) {
            write(file, "before");
            const std::string id = store.backup({seabass::pathToUtf8(file)}, "one-more").id;
            write(file, "after");
            return UndoableBackup{seabass::gui::pathToQString(backupDir), QString::fromStdString(id)};
        };
        if (which == "db") {
            library = scratch.path / "Engine Library" / "Database2" / "m.db";
            backups.front() = addRecord(library);
        } else if (which == "created") {
            library = scratch.path / "Engine Library" / "Database2" / "m.db";
            fs::create_directories(library.parent_path());
            fs::remove(library);
            const std::string id = store.backup({}, "created", {seabass::pathToUtf8(library)}).id;
            write(library, "created by the save");
            backups.front() = UndoableBackup{seabass::gui::pathToQString(backupDir), QString::fromStdString(id)};
        } else if (which == "stops before") {
            backups.push_back(addRecord(second));
        }
        bool wrote = false;
        const auto status = [&](const QString &text) {
            if (!wrote && text.startsWith(QStringLiteral("Putting back file"))) {
                wrote = true;
                write(library, "theirs, saved meanwhile");
                if (which == "stops before") {
                    write(backupDir / seabass::pathFromUtf8(saved.anlzRecord) / "backup.zip", "damaged");
                }
            }
        };
        CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), status, seabass::gui::pathToQString(saved.pioneer), {});
        const SaveLoopResult result = runSaveLoop({std::make_shared<RestoreBackupsChange>(backups)}, ctx);
        const bool secondBack = which != "stops before" || read(second) == "after";
        const bool said = which == "stops before" || result.error.contains(QStringLiteral("another program changed it"));
        if (!wrote || read(library) != "theirs, saved meanwhile" || read(saved.anlz) != "anlz-after" || !secondBack || !said
            || result.error.isEmpty()) {
            std::cerr << "FAILED: a library saved during the undo (" << which << "): wrote " << wrote << " \"" << read(library)
                      << "\" \"" << read(saved.anlz) << "\" second back " << secondBack << ": " << result.error.toStdString()
                      << std::endl;
            return 1;
        }
    }
    std::cout << "case 16c (a library saved while the undo writes is left alone) OK\n";

    // 16e. And saved between the look and the replace: right after the look
    //      (0), or whenever one asks whether the file is open. A database
    //      without a log is asked about up to the replace itself.
    for (int nth = 0, asks = nth; asks >= nth; ++nth) {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_between");
        const SavedStick saved(scratch.path);
        const fs::path backupDir = scratch.path / "Seabass" / "backups";
        const fs::path library = scratch.path / "Engine Library" / "Database2" / "m.db";
        FilesystemBackupStore store(seabass::pathToUtf8(backupDir));
        write(library, "before");
        const std::string id = store.backup({seabass::pathToUtf8(library)}, "one-more").id;
        write(library, "after");
        std::vector<UndoableBackup> backups = saved.backups;
        backups.front() = UndoableBackup{seabass::gui::pathToQString(backupDir), QString::fromStdString(id)};
        bool puttingBack = false;
        const auto status = [&](const QString &text) {
            puttingBack = puttingBack || text.startsWith(QStringLiteral("Putting back file"));
        };
        asks = 0;
        seabass::infrastructure::fileIsOpenForTesting() = [&](const std::string &file) {
            if (puttingBack && read(library) == "after" && file == seabass::pathToUtf8(library) && ++asks == nth) {
                write(library, "theirs, saved meanwhile");
            }
            return false;
        };
        if (nth == 0) {
            FilesystemBackupStore::setBeforeSettleForTesting([&](const std::string &) {
                if (read(library) == "after") {
                    write(library, "theirs, saved meanwhile");
                }
            });
        }
        CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), status, seabass::gui::pathToQString(saved.pioneer), {});
        const SaveLoopResult result = runSaveLoop({std::make_shared<RestoreBackupsChange>(backups)}, ctx);
        seabass::infrastructure::fileIsOpenForTesting() = nullptr;
        FilesystemBackupStore::setBeforeSettleForTesting(nullptr);
        const bool theirs = asks >= nth;
        if (read(library) != (theirs ? "theirs, saved meanwhile" : "before") || result.error.isEmpty() == theirs || (nth == 1 && !theirs)) {
            std::cerr << "FAILED: a library saved at look " << nth << " of the undo: \"" << read(library) << "\" "
                      << result.error.toStdString() << std::endl;
            return 1;
        }
    }
    std::cout << "case 16e (a library saved right before it is replaced is left alone) OK\n";

    // 16f. It fails after it replaced the database, at the -shm beside it: the
    //      new m.db is the undo's own, and goes back with the rest.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_shm");
        const SavedStick saved(scratch.path);
        const fs::path backupDir = scratch.path / "Seabass" / "backups";
        const fs::path library = scratch.path / "Engine Library" / "Database2" / "m.db";
        const fs::path shm = library.parent_path() / "m.db-shm";
        FilesystemBackupStore store(seabass::pathToUtf8(backupDir));
        write(library, "before");
        const std::string id = store.backup({seabass::pathToUtf8(library)}, "one-more").id;
        write(library, "after");
        std::vector<UndoableBackup> backups = saved.backups;
        backups.front() = UndoableBackup{seabass::gui::pathToQString(backupDir), QString::fromStdString(id)};
        int asked = 0;
        FilesystemBackupStore::setBeforeRemovalForTesting([&](const std::string &file) {
            if (file != seabass::pathToUtf8(shm)) {
                return;
            }
            if (++asked == 1) {
                write(shm / "in the way", "cannot be removed as a file");
            } else {
                fs::remove_all(shm);
            }
        });
        const SaveLoopResult result = [&] {
            const seabass::infrastructure::NeverWait noWait;
            CancellationToken token;
            SaveContext ctx(token, application::NullProgressReporter::instance(), {}, seabass::gui::pathToQString(saved.pioneer), {});
            return runSaveLoop({std::make_shared<RestoreBackupsChange>(backups)}, ctx);
        }();
        FilesystemBackupStore::setBeforeRemovalForTesting(nullptr);
        if (asked == 0 || read(library) != "after" || read(saved.anlz) != "anlz-after" || !result.error.contains(QStringLiteral("m.db-shm"))
            || result.error.contains(QStringLiteral("another program changed"))) {
            std::cerr << "FAILED: an undo that stops after it replaced m.db: asked " << asked << " \"" << read(library) << "\" \""
                      << read(saved.anlz) << "\" " << result.error.toStdString() << std::endl;
            return 1;
        }
    }
    std::cout << "case 16f (a database the undo replaced before it stopped goes back with the rest) OK\n";

    // 16g. A database with a log beside it, and another program saves to it
    //      after the undo asked and before SQLite settles that log, or while
    //      SQLite waits for that program: its row stays, and the undo says so.
    //      The same between the last look and SQLite's open, and as SQLite
    //      lets go, while the folder is flushed, or while a virus scanner
    //      has the log SQLite emptied. And while the older one is written
    //      beside it, for which there is no room: with a log and without, the
    //      rollback leaves theirs as well.
    for (const std::string when : {"before it is settled", "folded in before it is settled", "while SQLite waits",
                                   "right before SQLite opens it", "while the folder is flushed", "while a scanner has the emptied log",
                                   "as the room runs out", "folded in as the room runs out, no log"}) {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_settles");
        const SavedStick saved(scratch.path);
        const fs::path backupDir = scratch.path / "Seabass" / "backups";
        const fs::path library = scratch.path / "Engine Library" / "Database2" / "m.db";
        const std::string db = seabass::pathToUtf8(library);
        fs::create_directories(library.parent_path());
        const auto open = [&db](bool folds) {
            sqlite3 *handle = nullptr;
            sqlite3_open(db.c_str(), &handle);
            sqlite3_db_config(handle, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, folds ? 0 : 1, nullptr);
            return handle;
        };
        const auto run = [](sqlite3 *handle, const char *sql) { return sqlite3_exec(handle, sql, nullptr, nullptr, nullptr) == SQLITE_OK; };
        sqlite3 *first = open(true);
        bool ok = run(first, "PRAGMA journal_mode=WAL; CREATE TABLE t(x); INSERT INTO t VALUES ('before')");
        sqlite3_close(first);
        FilesystemBackupStore store(seabass::pathToUtf8(backupDir));
        const std::string id = store.backup({db}, "one-more").id;
        const bool noLog = when.ends_with("no log");
        sqlite3 *ours = open(noLog);
        ok = ok && run(ours, "INSERT INTO t VALUES ('after')");
        sqlite3_close(ours);
        const fs::path wal = seabass::pathFromUtf8(db + "-wal");
        ok = ok && seabass::infrastructure::sidecarHasContent(wal) != noLog;
        std::vector<UndoableBackup> backups = saved.backups;
        backups.front() = UndoableBackup{seabass::gui::pathToQString(backupDir), QString::fromStdString(id)};
        const bool waits = when == "while SQLite waits";
        bool wrote = false;
        std::thread closes;
        const auto theyWrite = [&](const std::string &file) {
            if (wrote || file != db) {
                return;
            }
            sqlite3 *theirs = open(waits || when.starts_with("folded"));
            wrote = run(theirs, "BEGIN IMMEDIATE; INSERT INTO t VALUES ('theirs')");
            const auto save = [theirs, run] {
                run(theirs, "COMMIT");
                sqlite3_close(theirs);
            };
            if (waits) {
                closes = std::thread([save] {
                    std::this_thread::sleep_for(std::chrono::milliseconds(600));
                    save();
                });
            } else {
                save();
            }
        };
        bool settles = false;
        int looks = 0;
        if (when.starts_with("while a scanner")) {
            // Held from when SQLite has settled the -wal; a few looks later
            // they save, and then it is let go.
            const std::string journal = db + "-journal";
            write(seabass::pathFromUtf8(journal), std::string(512, '\0'));
            const auto held = [&, journal](const std::string &file) {
                return file == journal && looks < 12 && !seabass::infrastructure::sidecarHasContent(wal);
            };
            seabass::infrastructure::fileIsOpenForTesting() = held;
            seabass::infrastructure::fileIsUnreadableForTesting() = [&, held](const std::string &file) {
                if (!held(file)) {
                    return false;
                }
                if (++looks == 10) {
                    theyWrite(db);
                }
                return true;
            };
        } else if (when.find("room runs out") != std::string::npos) {
            seabass::infrastructure::setDurableStepFailureForTests([&](const std::string &path, seabass::infrastructure::DurableStep) {
                if (wrote || path != db + ".tmp-seabass-write") {
                    return 0;
                }
                theyWrite(db);
                return ENOSPC;
            });
        } else if (waits) {
            FilesystemBackupStore::setSettleHooksForTesting(theyWrite, {}, false);
        } else if (when.starts_with("right before")) {
            FilesystemBackupStore::setSettleHooksForTesting({}, {}, false, theyWrite);
        } else if (when.starts_with("while the folder")) {
            FilesystemBackupStore::setSettleHooksForTesting({}, {}, false, [&settles](const std::string &) { settles = true; });
            seabass::infrastructure::setDirectorySyncFailureForTests([&](const std::string &folder) {
                if (settles && folder == seabass::pathToUtf8(library.parent_path())) {
                    theyWrite(db);
                }
                return std::error_code();
            });
        } else {
            FilesystemBackupStore::setBeforeSettleForTesting(theyWrite);
        }
        CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), {}, seabass::gui::pathToQString(saved.pioneer), {});
        const SaveLoopResult result = runSaveLoop({std::make_shared<RestoreBackupsChange>(backups)}, ctx);
        FilesystemBackupStore::setSettleHooksForTesting({}, {}, false);
        FilesystemBackupStore::setBeforeSettleForTesting(nullptr);
        seabass::infrastructure::setDirectorySyncFailureForTests(nullptr);
        seabass::infrastructure::setDurableStepFailureForTests(nullptr);
        seabass::infrastructure::fileIsOpenForTesting() = nullptr;
        seabass::infrastructure::fileIsUnreadableForTesting() = nullptr;
        if (closes.joinable()) {
            closes.join();
        }
        int theirs = 0;
        sqlite3 *after = open(false);
        sqlite3_exec(after, "SELECT x FROM t WHERE x = 'theirs'", [](void *count, int, char **, char **) {
            ++*static_cast<int *>(count);
            return 0;
        }, &theirs, nullptr);
        sqlite3_close(after);
        if (!ok || !wrote || theirs != 1 || read(saved.anlz) != "anlz-after"
            || !result.error.contains(QStringLiteral("another program changed"))) {
            std::cerr << "FAILED: m.db saved " << when << ": set up " << ok << ", wrote " << wrote << ", their row " << theirs << ", \""
                      << read(saved.anlz) << "\" " << result.error.toStdString() << std::endl;
            return 1;
        }
    }
    std::cout << "case 16g (a database saved around the settling of its log is left alone) OK\n";

    // 16h. Another program takes a database with a log beside it to itself right
    //      before SQLite opens it, and keeps it. SQLite never got in, so
    //      nothing was written: the undo doesn't say it may have been, and the
    //      rollback doesn't wait for that program again (#523).
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_never_in");
        const SavedStick saved(scratch.path);
        const fs::path backupDir = scratch.path / "Seabass" / "backups";
        const fs::path library = scratch.path / "Engine Library" / "Database2" / "m.db";
        const std::string db = seabass::pathToUtf8(library);
        const fs::path wal = pathFromUtf8(db + "-wal");
        fs::create_directories(library.parent_path());
        const auto run = [&db](const char *sql) {
            sqlite3 *handle = nullptr;
            sqlite3_open(db.c_str(), &handle);
            sqlite3_db_config(handle, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, nullptr);
            const bool ok = sqlite3_exec(handle, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
            sqlite3_close(handle);
            return ok;
        };
        bool ok = run("CREATE TABLE t(x); INSERT INTO t VALUES ('before')");
        const std::string id = FilesystemBackupStore(seabass::pathToUtf8(backupDir)).backup({db}, "engine-save").id;
        ok = ok && run("PRAGMA journal_mode=WAL; INSERT INTO t VALUES ('after')") && seabass::infrastructure::sidecarHasContent(wal);
        const std::string dbAfter = read(library);
        const std::string walAfter = read(wal);
        bool taken = false;
        int rounds = 0;
        FilesystemBackupStore::setSettleHooksForTesting([&](const std::string &file) { rounds += file == db ? 1 : 0; }, {}, false,
                                                        [&](const std::string &file) { taken = taken || file == db; });
        const auto held = [&](const std::string &file) { return taken && file == db; };
        seabass::infrastructure::fileIsOpenForTesting() = held;
        seabass::infrastructure::fileIsUnreadableForTesting() = held;
        const SaveLoopResult result = runUndo(saved.pioneer, {{seabass::gui::pathToQString(backupDir), QString::fromStdString(id)}});
        seabass::infrastructure::fileIsOpenForTesting() = nullptr;
        seabass::infrastructure::fileIsUnreadableForTesting() = nullptr;
        FilesystemBackupStore::setSettleHooksForTesting({}, {}, false);
        if (!ok || !taken || read(library) != dbAfter || read(wal) != walAfter || rounds != 1
            || !result.error.contains(QStringLiteral("another program has it open")) || result.error.contains(QStringLiteral("may still hold"))) {
            std::cerr << "FAILED: case 16h: set up " << ok << ", taken " << taken << ", m.db " << (read(library) == dbAfter ? "as it was" : "CHANGED")
                      << ", its log " << (read(wal) == walAfter ? "as it was" : "CHANGED") << ", put back in " << rounds
                      << " rounds: " << result.error.toStdString() << std::endl;
            return 1;
        }
        std::cout << "case 16h (a database SQLite never got into is not said to be written) OK\n";
    }

#if defined(_WIN32)
    // 16i. The same gap between the last look and SQLite's open, and here the
    //      other program takes m.db with no sharing. SQLite on Windows tries a
    //      refused open again for more than a second, so it gets in once they
    //      let go. If they wrote nothing, the undo goes on. If they wrote it
    //      whole, theirs stays, and our log is set aside: it is of the older one.
    //      If they keep it, it is as it was, its log beside it.
    bool failed16i = false;
    enum class Hold { Short, ShortAndWritten, Stays };
    for (const Hold hold : {Hold::Short, Hold::ShortAndWritten, Hold::Stays}) {
        const std::string what = hold == Hold::Short ? "held for a second" : hold == Hold::ShortAndWritten ? "held for a second and written" : "held throughout";
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_no_sharing");
        const SavedStick saved(scratch.path);
        const fs::path backupDir = scratch.path / "Seabass" / "backups";
        const fs::path library = scratch.path / "Engine Library" / "Database2" / "m.db";
        const std::string db = seabass::pathToUtf8(library);
        const fs::path wal = seabass::pathFromUtf8(db + "-wal");
        fs::create_directories(library.parent_path());
        const auto run = [&db](const char *sql, bool folds) {
            sqlite3 *handle = nullptr;
            bool ran = sqlite3_open(db.c_str(), &handle) == SQLITE_OK;
            sqlite3_db_config(handle, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, folds ? 0 : 1, nullptr);
            ran = ran && sqlite3_exec(handle, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
            sqlite3_close(handle);
            return ran;
        };
        bool ok = run("PRAGMA journal_mode=WAL; CREATE TABLE t(x); INSERT INTO t VALUES ('before')", true);
        const std::string before = read(library);
        FilesystemBackupStore store(seabass::pathToUtf8(backupDir));
        const std::string id = store.backup({db}, "one-more").id;
        ok = ok && run("INSERT INTO t VALUES ('theirs')", true);
        const std::string theirs = read(library);
        write(library, before);
        ok = ok && run("INSERT INTO t VALUES ('after')", false);
        const std::string ours = read(wal);
        ok = ok && !ours.empty() && theirs != before && read(library) == before;
        std::vector<UndoableBackup> backups = saved.backups;
        backups.front() = UndoableBackup{seabass::gui::pathToQString(backupDir), QString::fromStdString(id)};

        HANDLE held = INVALID_HANDLE_VALUE;
        bool wrote = hold != Hold::ShortAndWritten;
        std::thread other;
        const auto takeIt = [&](const std::string &file) {
            if (file != db || held != INVALID_HANDLE_VALUE) {
                return;
            }
            held = CreateFileW(library.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (held == INVALID_HANDLE_VALUE || hold == Hold::Stays) {
                return;
            }
            other = std::thread([&] {
                std::this_thread::sleep_for(std::chrono::seconds(1));
                if (hold == Hold::ShortAndWritten) {
                    DWORD written = 0;
                    wrote = WriteFile(held, theirs.data(), static_cast<DWORD>(theirs.size()), &written, nullptr)
                        && written == theirs.size() && SetEndOfFile(held) && FlushFileBuffers(held);
                }
                CloseHandle(held);
            });
        };
        FilesystemBackupStore::setSettleHooksForTesting({}, {}, false, takeIt);
        const auto started = std::chrono::steady_clock::now();
        const SaveLoopResult result = runUndo(saved.pioneer, backups);
        const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
        FilesystemBackupStore::setSettleHooksForTesting({}, {}, false);
        ok = ok && held != INVALID_HANDLE_VALUE;
        if (other.joinable()) {
            other.join();
        } else if (held != INVALID_HANDLE_VALUE) {
            CloseHandle(held);
        }
        const bool sameBytes = read(library) == (hold == Hold::ShortAndWritten ? theirs : before);
        const bool ourLog = fs::exists(wal) && read(wal) == ours;
        // Beside theirs under its own name, SQLite would play it into theirs.
        const bool logAside = !fs::exists(wal) && !fs::exists(seabass::pathFromUtf8(db + "-journal"))
            && read(seabass::pathFromUtf8(db + "-wal.seabass-aside")) == ours;
        std::string rows;
        sqlite3 *after = nullptr;
        sqlite3_open(db.c_str(), &after);
        sqlite3_exec(after, "SELECT x FROM t", [](void *all, int, char **value, char **) {
            *static_cast<std::string *>(all) += std::string(value[0]) + ' ';
            return 0;
        }, &rows, nullptr);
        sqlite3_close(after);
        const std::string anlz = read(saved.anlz);
        std::cout << "case 16i, " << what << ": " << took << " ms, rows " << rows << ", m.db as expected " << sameBytes << ", our log there "
                  << ourLog << ", set aside " << logAside << ", \"" << anlz << "\", \"" << result.error.toStdString() << "\"\n";
        const bool right = hold == Hold::Short ? result.error.isEmpty() && rows == "before " && anlz == "anlz-before"
            : hold == Hold::ShortAndWritten
            ? sameBytes && logAside && rows == "before theirs " && anlz == "anlz-after" && result.error.contains(QStringLiteral("another program changed"))
            : sameBytes && ourLog && rows == "before after " && anlz == "anlz-after" && result.error.contains(QStringLiteral("another program has it open"))
                // Nothing was written, so nothing says it may have been.
                && !result.error.contains(QStringLiteral("may still hold"));
        if (!ok || !wrote || !right) {
            std::cerr << "FAILED: case 16i, m.db " << what << ": set up " << ok << ", wrote " << wrote << std::endl;
            failed16i = true;
        }
    }
    if (failed16i) {
        return 1;
    }
    std::cout << "case 16i (a database taken with no sharing right before SQLite opens it) OK\n";
#endif

    // 16d. What the undo wrote itself is nobody else's: one library in two
    //      backups goes back to the older. Nor is one another program only
    //      holds for a moment.
    for (const std::string name : {"export.pdb", "m.db"}) {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_twice");
        const SavedStick saved(scratch.path);
        const fs::path backupDir = scratch.path / "Seabass" / "backups";
        const fs::path library =
            name == "m.db" ? scratch.path / "Engine Library" / "Database2" / "m.db" : saved.pdb;
        FilesystemBackupStore store(seabass::pathToUtf8(backupDir));
        std::vector<UndoableBackup> backups;
        for (const std::string generation : {"generation 1", "generation 2"}) {
            write(library, generation);
            backups.push_back({seabass::gui::pathToQString(backupDir),
                               QString::fromStdString(store.backup({seabass::pathToUtf8(library)}, "part").id)});
        }
        write(library, "generation 3");
        std::optional<std::chrono::steady_clock::time_point> until;
        const auto status = [&](const QString &text) {
            if (!until && text.startsWith(QStringLiteral("Putting back file"))) {
                until = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
            }
        };
        const auto held = [&](const std::string &file) {
            return until && file == seabass::pathToUtf8(library) && std::chrono::steady_clock::now() < *until;
        };
        seabass::infrastructure::fileIsUnreadableForTesting() = held;
        seabass::infrastructure::fileIsOpenForTesting() = held;
        CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), status, seabass::gui::pathToQString(saved.pioneer), {});
        const SaveLoopResult result = runSaveLoop({std::make_shared<RestoreBackupsChange>(backups)}, ctx);
        seabass::infrastructure::fileIsUnreadableForTesting() = nullptr;
        seabass::infrastructure::fileIsOpenForTesting() = nullptr;
        if (!until || !result.error.isEmpty() || read(library) != "generation 1") {
            std::cerr << "FAILED: " << name << " in two backups: \"" << read(library) << "\" " << result.error.toStdString() << std::endl;
            return 1;
        }
    }
    std::cout << "case 16d (a library in two backups, held for a moment, is put back) OK\n";

    // 16j. The same, held with no sharing at the look right after the first of
    //      the two was put back, in one time step: by a virus scanner, which
    //      stops nothing, and by a program that writes it, whose write stays
    //      (#543).
    for (const std::string name : {"export.pdb", "m.db"}) {
        for (const bool writes : {false, true}) {
            const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_twice_held");
            const SavedStick saved(scratch.path);
            const fs::path backupDir = scratch.path / "Seabass" / "backups";
            const fs::path library =
                name == "m.db" ? scratch.path / "Engine Library" / "Database2" / "m.db" : saved.pdb;
            FilesystemBackupStore store(seabass::pathToUtf8(backupDir));
            std::vector<UndoableBackup> backups;
            for (const std::string generation : {"generation 1", "generation 2"}) {
                write(library, generation);
                backups.push_back({seabass::gui::pathToQString(backupDir),
                                   QString::fromStdString(store.backup({seabass::pathToUtf8(library)}, "part").id)});
            }
            write(library, "generation 3");
            using Clock = std::chrono::steady_clock;
            std::optional<Clock::time_point> until;
            bool written = false;
            const auto held = [&](const std::string &file) {
                if (file != seabass::pathToUtf8(library) || written || (!until && read(library) != "generation 2")) {
                    return false;
                }
                until = until.value_or(Clock::now() + std::chrono::milliseconds(200));
                if (Clock::now() < *until) {
                    return true;
                }
                if (writes) {
                    written = true;
                    write(library, "generation X");
                }
                return false;
            };
            // Its time is the one step's from the put-back on.
            const fs::file_time_type now = fs::file_time_type::clock::now();
            const fs::file_time_type step(now.time_since_epoch() - now.time_since_epoch() % std::chrono::seconds(2));
            seabass::infrastructure::fileTimeHooksForTesting() = {
                [&](const fs::path &file, fs::file_time_type real) { return file.filename() == library.filename() ? step : real; },
                [step] { return step - std::chrono::seconds(1); }};
            seabass::infrastructure::fileIsUnreadableForTesting() = held;
            seabass::infrastructure::fileIsOpenForTesting() = held;
            const SaveLoopResult result = runUndo(saved.pioneer, backups);
            seabass::infrastructure::fileIsUnreadableForTesting() = nullptr;
            seabass::infrastructure::fileIsOpenForTesting() = nullptr;
            seabass::infrastructure::fileTimeHooksForTesting() = {};
            const bool asMeant = writes ? !result.error.isEmpty() && read(library) == "generation X"
                                        : result.error.isEmpty() && read(library) == "generation 1";
            if (!until || !asMeant) {
                std::cerr << "FAILED: case 16j, " << name << (writes ? ", written" : ", not written") << ", held " << until.has_value()
                          << ": \"" << read(library) << "\" " << result.error.toStdString() << std::endl;
                return 1;
            }
        }
    }
    std::cout << "case 16j (a library held right after the undo put it back) OK\n";

    // 16k. The same at the look after the log of the first of the two went
    //      back beside it: what that log holds is not what m.db should (#584).
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_held_after_its_log");
        const SavedStick saved(scratch.path);
        const fs::path backupDir = scratch.path / "Seabass" / "backups";
        const fs::path library = scratch.path / "Engine Library" / "Database2" / "m.db";
        const fs::path wal = pathFromUtf8(seabass::pathToUtf8(library) + "-wal");
        FilesystemBackupStore store(seabass::pathToUtf8(backupDir));
        std::vector<UndoableBackup> backups;
        for (const std::string generation : {"generation 1", "generation 2"}) {
            write(library, generation);
            write(wal, "log of " + generation);
            backups.push_back({seabass::gui::pathToQString(backupDir),
                               QString::fromStdString(store.backup({seabass::pathToUtf8(library), seabass::pathToUtf8(wal)}, "part").id)});
        }
        write(library, "generation 3");
        write(wal, "log of generation 3");
        using Clock = std::chrono::steady_clock;
        std::optional<Clock::time_point> until;
        const auto held = [&](const std::string &file) {
            if (file != seabass::pathToUtf8(library)
                || (!until && (read(library) != "generation 2" || !fs::exists(wal) || read(wal) != "log of generation 2"))) {
                return false;
            }
            until = until.value_or(Clock::now() + std::chrono::milliseconds(200));
            return Clock::now() < *until;
        };
        const fs::file_time_type now = fs::file_time_type::clock::now();
        const fs::file_time_type step(now.time_since_epoch() - now.time_since_epoch() % std::chrono::seconds(2));
        seabass::infrastructure::fileTimeHooksForTesting() = {
            [&](const fs::path &file, fs::file_time_type real) { return file.filename() == library.filename() ? step : real; },
            [step] { return step - std::chrono::seconds(1); }};
        seabass::infrastructure::fileIsUnreadableForTesting() = held;
        seabass::infrastructure::fileIsOpenForTesting() = held;
        const SaveLoopResult result = runUndo(saved.pioneer, backups);
        seabass::infrastructure::fileIsUnreadableForTesting() = nullptr;
        seabass::infrastructure::fileIsOpenForTesting() = nullptr;
        seabass::infrastructure::fileTimeHooksForTesting() = {};
        if (!until || !result.error.isEmpty() || read(library) != "generation 1" || !fs::exists(wal) || read(wal) != "log of generation 1") {
            std::cerr << "FAILED: case 16k, held " << until.has_value() << ": \"" << read(library) << "\", log \""
                      << (fs::exists(wal) ? read(wal) : std::string()) << "\" " << result.error.toStdString() << std::endl;
            return 1;
        }
    }
    std::cout << "case 16k (a library held right after its log was put back) OK\n";

    // 17. Any other change is refused for a damaged file, as before (#292).
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_change_damaged");
        const SavedStick saved(scratch.path);
        const DamagedFile damaged(saved.anlz, "anlz-after");
        CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), {}, seabass::gui::pathToQString(saved.pioneer), {});
        ctx.beginChange({});
        std::string refused;
        try {
            ctx.protectForThisChange(seabass::pathToUtf8(saved.anlz));
        } catch (const std::exception &e) {
            refused = e.what();
        }
        if (refused.find("ANLZ0000.EXT aside") == std::string::npos) {
            std::cerr << "FAILED: a change over a damaged file was not refused: " << refused << std::endl;
            return 1;
        }
    }
    std::cout << "case 17 (an ordinary change is refused for a damaged file) OK\n";

    // 18. A damaged database is left out of the undo's own copy with its
    //     -wal, which reads: alone in a record, that log would be put beside
    //     another generation of the database and replayed over it. The other
    //     file of the save is copied as ever (#295).
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_damaged_database");
        const SavedStick saved(scratch.path);
        const fs::path db = scratch.path / "Engine Library" / "Database2" / "m.db";
        const fs::path wal = pathFromUtf8(seabass::pathToUtf8(db) + "-wal");
        write(db, "db-before");
        write(wal, "wal-before");
        const fs::path backupDir = scratch.path / "Seabass" / "backups";
        const std::string record = FilesystemBackupStore(seabass::pathToUtf8(backupDir))
                                       .backup({seabass::pathToUtf8(wal), seabass::pathToUtf8(saved.pdb), seabass::pathToUtf8(db)}, "engine-save")
                                       .id;
        write(db, "db-after");
        write(wal, "wal-after");
        const DamagedFile damaged(db, "db-after");
        const SaveLoopResult result = runUndo(saved.pioneer, {{seabass::gui::pathToQString(backupDir), QString::fromStdString(record)}});
        const std::vector<std::string> kept = keptBeforeTheUndo(scratch.path);
        const QString notes = result.notes.join(QLatin1Char(' '));
        if (!result.error.isEmpty() || read(db) != "db-before" || read(wal) != "wal-before" || kept != std::vector<std::string>{"export.pdb"}
            || !notes.contains(QStringLiteral("One file was damaged on the stick (m.db)"))) {
            std::cerr << "FAILED: an undo over a damaged database: \"" << read(db) << "\" \"" << read(wal) << "\" " << result.error.toStdString()
                      << " notes: " << notes.toStdString() << " kept";
            for (const std::string &name : kept) {
                std::cerr << " " << name;
            }
            std::cerr << std::endl;
            return 1;
        }
    }
    std::cout << "case 18 (a damaged database is left out of the undo's copy with its -wal) OK\n";

    // 18b. The same with times as FAT keeps them, right after the write: what
    //      a damaged database holds can't be compared, so the undo waits until
    //      its time tells (#517). One written while it waits stays, and so does
    //      one another program has open by then.
    //      Windows naming the program that has it open: so does the refusal
    //      (#520).
    enum class Meanwhile { Nothing, TheyWrite, TheyHaveItOpen, EngineDjHasItOpen };
    for (const Meanwhile meanwhile : {Meanwhile::Nothing, Meanwhile::TheyWrite, Meanwhile::TheyHaveItOpen, Meanwhile::EngineDjHasItOpen}) {
        const bool theyWrite = meanwhile == Meanwhile::TheyWrite;
        const bool named = meanwhile == Meanwhile::EngineDjHasItOpen;
        const bool open = meanwhile == Meanwhile::TheyHaveItOpen || named;
        const std::string what = std::string("case 18b") + (theyWrite ? ", written meanwhile" : named ? ", open in Engine DJ meanwhile" : open ? ", open meanwhile" : "");
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_damaged_database_fat");
        const SavedStick saved(scratch.path);
        const fs::path db = scratch.path / "Engine Library" / "Database2" / "m.db";
        const fs::path wal = pathFromUtf8(seabass::pathToUtf8(db) + "-wal");
        write(db, "db-before");
        write(saved.pdb, "pdb-before");
        write(wal, "wal-before");
        const fs::path backupDir = scratch.path / "Seabass" / "backups";
        const std::string record = FilesystemBackupStore(seabass::pathToUtf8(backupDir))
                                       .backup({seabass::pathToUtf8(wal), seabass::pathToUtf8(saved.pdb), seabass::pathToUtf8(db)}, "engine-save")
                                       .id;
        write(saved.pdb, "pdb-after");
        write(db, "db-after");
        write(wal, "wal-after");
        const DamagedFile damaged(db, "db-after");
        const FatTimes times;
        const SaveLoopResult result = runUndoAnd(
            saved.pioneer,
            std::make_shared<RestoreBackupsChange>(
                std::vector<UndoableBackup>{{seabass::gui::pathToQString(backupDir), QString::fromStdString(record)}}),
            QStringLiteral("Making sure that nothing is still writing"), [&] {
                if (theyWrite) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(2100));  // into the next step
                    write(db, "theirs");
                } else if (open) {
                    seabass::infrastructure::fileIsOpenForTesting() = [&db](const std::string &path) { return pathFromUtf8(path) == db; };
                    if (named) {
                        heldByEngineDj(db);
                    }
                }
            });
        seabass::infrastructure::fileIsOpenForTesting() = nullptr;
        seabass::infrastructure::whoHasOpenForTesting() = nullptr;
        const bool asMeant = named
            ? result.error == QStringLiteral("Undo Last Save stopped: the Engine library could not be put back: Engine DJ has it open. "
                                             "Nothing was changed. Close Engine DJ, then press Undo Last Save again.")
                && read(db) == "db-after" && read(wal) == "wal-after" && read(saved.pdb) == "pdb-after"
            : theyWrite || open
            ? result.error == QStringLiteral("Undo Last Save stopped: the Engine library could not be put back: another program %1. "
                                             "Nothing was changed. Close that program, then press Undo Last Save again.")
                                  .arg(open ? QStringLiteral("has it open") : QStringLiteral("is still writing there"))
                && read(db) == (open ? "db-after" : "theirs") && read(wal) == "wal-after" && read(saved.pdb) == "pdb-after"
            : result.error.isEmpty() && read(db) == "db-before" && read(wal) == "wal-before" && read(saved.pdb) == "pdb-before";
        if (!asMeant) {
            std::cerr << "FAILED: " << what << ": \"" << read(db) << "\" \"" << read(wal) << "\" \"" << read(saved.pdb) << "\" "
                      << result.error.toStdString() << std::endl;
            return 1;
        }
        std::cout << what << " (a damaged database on FAT) OK\n";
    }

    // 18c. After a cut-off run and the yes, another program writes the damaged
    //      library while the backups are checked: it stays (#517). Or it reads
    //      again by then: a copy of it is kept, and nothing else is said.
    for (const bool thePdb : {false, true}) {
        for (const bool readsAgain : {false, true}) {
            const std::string what = std::string("case 18c, ") + (thePdb ? "export.pdb" : "m.db") + (readsAgain ? ", reads again" : ", theirs");
            const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_damaged_then_written");
            const SavedStick saved(scratch.path);
            const fs::path db = scratch.path / "Engine Library" / "Database2" / "m.db";
            write(db, "db-before");
            write(saved.pdb, "pdb-before");
            const fs::path backupDir = scratch.path / "Seabass" / "backups";
            const std::string record = FilesystemBackupStore(seabass::pathToUtf8(backupDir))
                                           .backup({seabass::pathToUtf8(saved.pdb), seabass::pathToUtf8(db)}, "engine-save")
                                           .id;
            write(saved.pdb, "pdb-after");
            write(db, "db-after");
            const fs::path file = thePdb ? saved.pdb : db;
            const std::string damagedBytes = read(file);
            bool healed = false;
            const FatTimes times;
            seabass::infrastructure::readStopsAtForTesting() = [&](const std::string &path) -> std::optional<std::size_t> {
                return !healed && pathFromUtf8(path) == file && read(file) == damagedBytes ? std::optional<std::size_t>(3) : std::nullopt;
            };
            const auto undo = [&](const UndoAsked &yes) {
                auto change = std::make_shared<RestoreBackupsChange>(
                    std::vector<UndoableBackup>{{seabass::gui::pathToQString(backupDir), QString::fromStdString(record)}});
                change->compareAfterCutOff({}, false);
                change->allowOver(yes);
                return change;
            };
            const SaveLoopResult asked = runUndoAnd(saved.pioneer, undo({}), QStringLiteral("Making sure that nothing is still writing"), [] {});
            const SaveLoopResult result = runUndoAnd(saved.pioneer, undo(asked.undoAsk), QStringLiteral("Checking the backups of that save"), [&] {
                if (readsAgain) {
                    healed = true;
                } else {
                    write(file, "theirs");
                }
            });
            seabass::infrastructure::readStopsAtForTesting() = nullptr;
            const std::vector<std::string> kept = keptBeforeTheUndo(scratch.path);
            const QString notes = result.notes.join(QLatin1Char(' '));
            const bool copied = std::find(kept.begin(), kept.end(), seabass::pathToUtf8(file.filename())) != kept.end();
            const bool asMeant = readsAgain
                ? result.error.isEmpty() && read(db) == "db-before" && read(saved.pdb) == "pdb-before" && copied
                    && !notes.contains(QStringLiteral("no copy was kept"))
                : result.error.contains(QStringLiteral("could not be put back: another program changed it")) && read(file) == "theirs"
                    && read(thePdb ? db : saved.pdb) == (thePdb ? "db-after" : "pdb-after");
            if (asked.undoAsk.empty() || !asMeant) {
                std::cerr << "FAILED: " << what << ": asked about " << asked.undoAsk.size() << " (" << asked.error.toStdString() << "), \""
                          << read(db) << "\" \"" << read(saved.pdb) << "\" copied " << copied << " notes: " << notes.toStdString() << " / "
                          << result.error.toStdString() << std::endl;
                return 1;
            }
            std::cout << what << " (a damaged library after the yes) OK\n";
        }
    }

    // 18d. On FAT under Windows a write moves the file's time only once it is
    //      flushed or the file is closed, however long that takes. So a file
    //      that doesn't read isn't replaced while another program has it open,
    //      nor is anything asked about it (#517).
    enum class When { BeforeAsked, WhileChecked, WhilePutBack, WhilePutBackByName };
    //      Windows naming the program: the refusal names it too (#520).
    //      Let go of right after a look at its time, or right before the
    //      question who has it open: the look had the time from before their
    //      write, and by the next step the file is free. Whichever look or
    //      question it is, their write stays (#577).
    bool wentOver = false;
    for (const When when : {When::BeforeAsked, When::WhileChecked, When::WhilePutBack, When::WhilePutBackByName}) {
        std::vector<int> hows{0, 1, 2};
        for (int nth = 1; nth <= 8 && when == When::WhilePutBack; ++nth) {
            hows.push_back(10 + nth);
            hows.push_back(20 + nth);
        }
        for (const int how : hows) {
            const int afterLook = how > 10 && how < 20 ? how - 10 : 0;
            const int beforeQuestion = how > 20 ? how - 20 : 0;
            const bool letsGo = how == 0 || how > 10;
            const bool named = how == 2;
            if (named && when != When::BeforeAsked && when != When::WhileChecked) {
                continue;
            }
            const std::string what = std::string("case 18d, ")
                + (when == When::BeforeAsked        ? "before it is asked"
                       : when == When::WhileChecked ? "while the backups are checked"
                       : when == When::WhilePutBack ? "while it is written beside"
                                                    : "while it is written beside, with a log")
                + (afterLook            ? ", let go of after look " + std::to_string(afterLook) + " at its time"
                       : beforeQuestion ? ", let go of before question " + std::to_string(beforeQuestion) + " who has it"
                                        : std::string())
                + (how > 10 ? "" : letsGo ? ", let go of" : named ? ", held to the end by Engine DJ" : ", held to the end");
            const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_damaged_held");
            const SavedStick saved(scratch.path);
            const fs::path db = scratch.path / "Engine Library" / "Database2" / "m.db";
            const fs::path wal = pathFromUtf8(seabass::pathToUtf8(db) + "-wal");
            write(db, "db-before");
            write(saved.pdb, "pdb-before");
            const fs::path backupDir = scratch.path / "Seabass" / "backups";
            const std::string record = FilesystemBackupStore(seabass::pathToUtf8(backupDir))
                                           .backup({seabass::pathToUtf8(saved.pdb), seabass::pathToUtf8(db)}, "engine-save")
                                           .id;
            write(saved.pdb, "pdb-after");
            // Their write changes neither the size nor the first bytes.
            const std::string cut = std::string(4096, 'd');
            const std::string theirs = std::string(2048, 'd') + std::string(2048, 't');
            if (when == When::BeforeAsked) {
                // At the start of a time step, so the undo waits for more than
                // a second after their write before it asks who has the file.
                while (fs::file_time_type::clock::now().time_since_epoch() % std::chrono::seconds(2) > std::chrono::milliseconds(100)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            }
            write(db, cut);
            if (when == When::WhilePutBackByName) {
                write(wal, "wal-after");
            }
            seabass::infrastructure::readStopsAtForTesting() = [&](const std::string &path) -> std::optional<std::size_t> {
                return pathFromUtf8(path) == db && read(db) != "db-before" ? std::optional<std::size_t>(300) : std::nullopt;
            };
            const FatTimes times;
            std::atomic<bool> open{false};
            std::atomic<int> soFar{0};
            fs::file_time_type wasWritten;
            seabass::infrastructure::fileTimeHooksForTesting().time =
                [&, step = seabass::infrastructure::fileTimeHooksForTesting().time](const fs::path &file, fs::file_time_type real) {
                    if (!open || file.filename() != "m.db") {
                        return step(file, real);
                    }
                    if (afterLook && ++soFar == afterLook) {
                        open = false;
                    }
                    return wasWritten;
                };
            seabass::infrastructure::fileIsOpenForTesting() = [&](const std::string &path) { return open && pathFromUtf8(path) == db; };
            if (named) {
                heldByEngineDj(db, &open);
            }
            if (how > 10) {
                // Windows says who has it, and that nobody has.
                using seabass::infrastructure::FileHolders;
                seabass::infrastructure::whoHasOpenForTesting() = [&](const std::string &path) -> std::optional<FileHolders> {
                    if (pathFromUtf8(path) != db) {
                        return std::nullopt;
                    }
                    if (!open) {
                        return FileHolders{FileHolders::Answer::Nobody, {}};
                    }
                    if (beforeQuestion && ++soFar == beforeQuestion) {
                        open = false;
                        return FileHolders{FileHolders::Answer::Nobody, {}};
                    }
                    return FileHolders{FileHolders::Answer::Others, {{4242, "Engine DJ"}}};
                };
            }
            std::thread closes;
            const auto writesAndKeepsItOpen = [&](std::chrono::milliseconds until) {
                wasWritten = seabass::infrastructure::lastWriteTime(db);
                std::this_thread::sleep_for(std::chrono::milliseconds(2100));  // its time, when it comes, is a later one
                open = true;
                write(db, theirs);
                if (how == 0) {
                    closes = std::thread([&open, until] {
                        std::this_thread::sleep_for(until);
                        open = false;
                    });
                }
            };
            const auto undo = [&](const UndoAsked &yes) {
                auto change = std::make_shared<RestoreBackupsChange>(
                    std::vector<UndoableBackup>{{seabass::gui::pathToQString(backupDir), QString::fromStdString(record)}});
                change->compareAfterCutOff({}, false);
                change->allowOver(yes);
                return change;
            };
            const QString waiting = QStringLiteral("Making sure that nothing is still writing");
            SaveLoopResult result = runUndoAnd(saved.pioneer, undo({}), waiting, [&] {
                if (when == When::BeforeAsked) {
                    writesAndKeepsItOpen(std::chrono::milliseconds(500));
                }
            });
            bool asMeant = false;
            if (when == When::BeforeAsked) {
                const auto asked = result.undoAsk.find(application::normalizedPathKey(seabass::pathToUtf8(db)));
                asMeant = letsGo ? asked != result.undoAsk.end() && asked->second.modified == seabass::infrastructure::lastWriteTime(db)
                          : named ? result.undoAsk.empty()
                        && result.error == QStringLiteral("Undo Last Save did not restore anything: Engine DJ has the Engine "
                                                          "library open. Close Engine DJ, then press Undo Last Save again.")
                                 : result.undoAsk.empty()
                        && result.error == QStringLiteral("Undo Last Save did not restore anything: another program has the Engine "
                                                          "library open. Close that program, then press Undo Last Save again.");
            } else {
                bool wrote = false;
                const auto during = [&] {
                    if (!std::exchange(wrote, true)) {
                        writesAndKeepsItOpen(std::chrono::seconds(2));
                    }
                };
                if (when != When::WhileChecked) {
                    seabass::infrastructure::setDurableStepFailureForTests(
                        [&, beside = std::string(when == When::WhilePutBack ? "m.db.tmp-seabass-write" : "m.db.seabass-restored")](
                            const std::string &path, seabass::infrastructure::DurableStep) {
                            if (path.find(beside) != std::string::npos) {
                                during();
                            }
                            return 0;
                        });
                }
                result = runUndoAnd(saved.pioneer, undo(result.undoAsk), QStringLiteral("Checking the backups of that save"), [&] {
                    if (when == When::WhileChecked) {
                        during();
                    }
                });
                seabass::infrastructure::setDurableStepFailureForTests(nullptr);
                asMeant = wrote
                    // The undo copies it first, which a file held to the end stops.
                    && result.error.contains(letsGo ? QStringLiteral("could not be put back: another program changed it")
                                             : when == When::WhileChecked ? (named ? QStringLiteral("(Engine DJ has it open)")
                                                                                   : QStringLiteral("(another program has it open)"))
                                                    : QStringLiteral("could not be put back: another program has it open"))
                    // Nothing was written to it.
                    && !result.error.contains(QStringLiteral("may still hold"))
                    && (when != When::WhilePutBackByName || letsGo || read(wal) == "wal-after");
            }
            if (closes.joinable()) {
                closes.join();
            }
            seabass::infrastructure::fileIsOpenForTesting() = nullptr;
            seabass::infrastructure::whoHasOpenForTesting() = nullptr;
            seabass::infrastructure::readStopsAtForTesting() = nullptr;
            if (!asMeant || read(db) != theirs || read(saved.pdb) != "pdb-after") {
                std::cerr << "FAILED: " << what << ": m.db " << (read(db) == theirs ? "theirs" : "NOT theirs") << ", \"" << read(saved.pdb)
                          << "\", asked about " << result.undoAsk.size() << ": " << result.error.toStdString() << std::endl;
                if (how > 10) {
                    wentOver = true;
                    continue;  // all of them are told
                }
                return 1;
            }
            std::cout << what << " (a damaged database another program has open) OK\n";
        }
    }
    if (wentOver) {
        return 1;
    }

    // 18e. The -wal does not read when the undo copies it, so no copy of it is
    //      kept, and reads again when SQLite settles it. SQLite can't remove
    //      it, only empty it (a virus scanner has it, on Windows), and nor can
    //      the undo after it, which fails with that: what only the log held is
    //      gone, and that is said (#517).
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_log_settled");
        const SavedStick saved(scratch.path);
        const fs::path library = scratch.path / "Engine Library" / "Database2" / "m.db";
        const std::string db = seabass::pathToUtf8(library);
        const fs::path wal = pathFromUtf8(db + "-wal");
        const fs::path backupDir = scratch.path / "Seabass" / "backups";
        fs::create_directories(library.parent_path());
        const auto run = [&db](const char *sql) {
            sqlite3 *handle = nullptr;
            sqlite3_open(db.c_str(), &handle);
            sqlite3_db_config(handle, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, nullptr);
            const bool ok = sqlite3_exec(handle, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
            sqlite3_close(handle);
            return ok;
        };
        bool ok = run("CREATE TABLE t(x); INSERT INTO t VALUES ('before')");
        const std::string id = FilesystemBackupStore(seabass::pathToUtf8(backupDir)).backup({db}, "engine-save").id;
        ok = ok && run("PRAGMA journal_mode=WAL; INSERT INTO t VALUES ('after')") && seabass::infrastructure::sidecarHasContent(wal);
        bool healed = false;
        seabass::infrastructure::readStopsAtForTesting() = [&](const std::string &path) -> std::optional<std::size_t> {
            return !healed && pathFromUtf8(path) == wal ? std::optional<std::size_t>(300) : std::nullopt;
        };
        FilesystemBackupStore::setBeforeSettleForTesting([&](const std::string &file) { healed = healed || pathFromUtf8(file) == library; });
        bool emptied = false;
        FilesystemBackupStore::setSettleHooksForTesting({}, [&](const std::string &file) {
            if (!emptied && pathFromUtf8(file) == library) {
                emptied = !seabass::infrastructure::sidecarHasContent(wal);
                write(wal, "");
            }
        }, false);
        std::chrono::steady_clock::time_point heldUntil{};
        FilesystemBackupStore::setBeforeRemovalForTesting([&](const std::string &file) {
            if (emptied && heldUntil == std::chrono::steady_clock::time_point{} && pathFromUtf8(file) == wal) {
                heldUntil = std::chrono::steady_clock::now() + seabass::infrastructure::ReplaceRetryFor + std::chrono::seconds(1);
            }
        });
        seabass::infrastructure::fileIsOpenForTesting() = [&](const std::string &file) {
            return pathFromUtf8(file) == wal && std::chrono::steady_clock::now() < heldUntil;
        };
        // The newest first: m.db, then export.pdb.
        const SaveLoopResult result = runUndo(saved.pioneer, {{seabass::gui::pathToQString(backupDir), QString::fromStdString(saved.pdbRecord)},
                                                              {seabass::gui::pathToQString(backupDir), QString::fromStdString(id)}});
        seabass::infrastructure::fileIsOpenForTesting() = nullptr;
        FilesystemBackupStore::setBeforeRemovalForTesting(nullptr);
        FilesystemBackupStore::setSettleHooksForTesting({}, {}, false);
        FilesystemBackupStore::setBeforeSettleForTesting(nullptr);
        seabass::infrastructure::readStopsAtForTesting() = nullptr;
        if (!ok || !emptied || read(saved.pdb) != "pdb-after" || result.rolledBack
            || !result.error.contains(QStringLiteral("m.db-wal was damaged on the stick before this undo"))
            || !result.error.contains(QStringLiteral("The Engine library may still hold what this undo wrote"))) {
            std::cerr << "FAILED: case 18e: made " << ok << ", emptied " << emptied << ", rolled back " << result.rolledBack << ", \""
                      << read(saved.pdb) << "\": " << result.error.toStdString() << std::endl;
            return 1;
        }
        std::cout << "case 18e (a log without a copy that the undo emptied is told of) OK\n";
    }

    // 19. The list of files waiting to be deleted is damaged as well: the
    //     undo is refused before it restores anything. Refused after, the
    //     damaged file it had replaced could not go back (#295).
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_damaged_list");
        const SavedStick saved(scratch.path);
        const fs::path list = seabass::infrastructure::paths::stickPendingDeletions(scratch.path);
        write(list, "a list that does not read");
        seabass::infrastructure::readStopsAtForTesting() = [list,
                                                            file = saved.anlz](const std::string &path) -> std::optional<std::size_t> {
            // Compared as paths: on Windows the product may name it with a mix of / and \.
            const bool damaged = pathFromUtf8(path) == list || (path == seabass::pathToUtf8(file) && read(file) == "anlz-after");
            return damaged ? std::optional<std::size_t>(3) : std::nullopt;
        };
        const SaveLoopResult result = runUndo(saved);
        seabass::infrastructure::readStopsAtForTesting() = nullptr;
        if (result.failedId != "undo:last-save" || read(saved.anlz) != "anlz-after" || read(saved.pdb) != "pdb-after"
            || !keptBeforeTheUndo(scratch.path).empty()) {
            std::cerr << "FAILED: an undo with a damaged list of pending deletions: \"" << read(saved.anlz) << "\" \"" << read(saved.pdb) << "\" rolled back "
                      << result.rolledBack << " " << result.error.toStdString() << std::endl;
            return 1;
        }
    }
    std::cout << "case 19 (a damaged list of pending deletions refuses the undo before it writes) OK\n";

    // 20. No room for the undo: nothing is written, and the person is told
    //     how much is needed and what to do about it (#428).
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_no_room");
        const SavedStick saved(scratch.path);
        FilesystemBackupStore::setRoomForTesting(100 * 1024);
        const SaveLoopResult result = runUndo(saved);
        FilesystemBackupStore::setRoomForTesting(std::nullopt);
        // 896 KB and 1 KB for the one file, and a few bytes.
        if (result.error
                != QStringLiteral("Undo Last Save needs about 0.9 MB free on the stick, and 0.0 MB are free. Nothing was "
                                  "changed. Remove files from the stick that aren't part of your music library, then press "
                                  "Undo Last Save again.")
            || read(saved.anlz) != "anlz-after" || read(saved.pdb) != "pdb-after") {
            std::cerr << "FAILED: an undo with no room: " << result.error.toStdString() << std::endl;
            return 1;
        }
    }
    std::cout << "case 20 (no room for the undo: how much, and what to do) OK\n";

    // 21. The backup itself is damaged: the one restored first, and the one
    //     after it, when what was put back is taken back.
    for (const bool first : {true, false}) {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_damaged_backup");
        const SavedStick saved(scratch.path);
        const fs::path archive =
            scratch.path / "Seabass" / "backups" / pathFromUtf8(first ? saved.anlzRecord : saved.pdbRecord) / "backup.zip";
        write(archive, std::string(read(archive).size(), 'x'));
        const SaveLoopResult result = runUndo(saved);
        const QString expected =
            (first ? QStringLiteral("Seabass can't read the backup of that save, so nothing was changed.")
                   : QStringLiteral("Seabass can't read the backup of that save. Nothing it had restored was kept."))
            + QStringLiteral(" If you have a full backup of this stick, press Restore\u2026 in Manage Backups.");
        if (result.error != expected || read(saved.anlz) != "anlz-after" || read(saved.pdb) != "pdb-after") {
            std::cerr << "FAILED: an undo from a damaged backup: " << result.error.toStdString() << std::endl;
            return 1;
        }
    }
    std::cout << "case 21 (a damaged backup: nothing changed, and what is left to do) OK\n";

    // 22. A file is damaged, so the undo has no copy of it to go back to: what
    //     stops the older backup is found before the damaged file is
    //     replaced (#428). A flipped byte in it, a moved song that is gone,
    //     and room for either backup but not for both.
    for (const std::string what : {"flipped", "moved", "room"}) {
        const ScratchStick scratch(seabass::testing::scratchRoot() / ("seabass_undo_checked_first_" + what));
        const DamagedDbStick stick(scratch.path);
        QString expected;
        if (what == "flipped") {
            const fs::path archive = stick.backupDir / pathFromUtf8(stick.saved.pdbRecord) / "backup.zip";
            std::uint64_t at = 0;
            {
                namespace sb = seabass::infrastructure::stick_backup;
                sb::PosixArchiveFile file(archive, sb::PosixArchiveFile::OpenMode::ReadOnly);
                at = sb::Zip64Reader::open(file).dataOffset(0);
            }
            std::string bytes = read(archive);
            bytes.at(at) = static_cast<char>(bytes.at(at) ^ 0x5a);
            write(archive, bytes);
            expected = QStringLiteral("Seabass can't read the backup of that save, so nothing was changed. If you have a full "
                                      "backup of this stick, press Restore\u2026 in Manage Backups.");
        } else if (what == "moved") {
            const fs::path contents = scratch.path / "Contents";
            FilesystemBackupStore(seabass::pathToUtf8(stick.backupDir))
                .recordMoved(stick.saved.pdbRecord, seabass::pathToUtf8(contents / "a.mp3"), seabass::pathToUtf8(contents / "b.mp3"), 3);
            expected = QStringLiteral("Undo Last Save stopped: that save moved Contents/a.mp3 to Contents/b.mp3, and now the file "
                                      "is in neither place. Put it back in one of them, then press Undo Last Save again. If you "
                                      "don't have it any more, you can restore a full backup of this stick from before that save "
                                      "in Manage Backups. Nothing was changed.");
        } else {
            // One byte less than case 23 has.
            FilesystemBackupStore::setRoomForTesting(1837082);
            expected = QStringLiteral("Undo Last Save needs about 1.8 MB free on the stick, and 1.7 MB are free. Nothing was "
                                      "changed. Remove files from the stick that aren't part of your music library, then press "
                                      "Undo Last Save again.");
        }
        const SaveLoopResult result = runUndo(stick.saved.pioneer, stick.backups);
        FilesystemBackupStore::setRoomForTesting(std::nullopt);
        const bool logged = read(scratch.path / "Seabass" / "seabass.log").find("as undoing the newer backups would leave it")
            != std::string::npos;
        if (result.error != expected || !stick.untouched(scratch.path) || logged != (what == "moved")) {
            std::cerr << "FAILED: an undo over a damaged file, older backup " << what << ": \"" << read(stick.db) << "\" \""
                      << read(stick.saved.pdb) << "\" " << result.error.toStdString() << std::endl;
            return 1;
        }
    }
    std::cout << "case 22 (with a damaged file, every backup is checked before anything is replaced) OK\n";

    // 23. Just enough room for both together: 8 bytes there; then 9 there,
    //     10 come back; no cluster more for either; and 897 KB for each.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_just_enough_room");
        const DamagedDbStick stick(scratch.path);
        FilesystemBackupStore::setRoomForTesting(1837083);
        const SaveLoopResult result = runUndo(stick.saved.pioneer, stick.backups);
        FilesystemBackupStore::setRoomForTesting(std::nullopt);
        if (!result.error.isEmpty() || read(stick.db) != "db-before" || read(stick.saved.pdb) != "pdb-before"
            || !result.notes.join(QLatin1Char(' ')).contains(QStringLiteral("One file was damaged on the stick (m.db)"))) {
            std::cerr << "FAILED: an undo over a damaged file with just enough room: " << result.error.toStdString() << std::endl;
            return 1;
        }
    }
    std::cout << "case 23 (a damaged file, and just enough room for every backup) OK\n";

    // 24. Cancelled while the backups are checked: nothing is replaced. Carry
    //     On's put-back is not called Undo Last Save.
    for (const bool carryOn : {false, true}) {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_check_cancelled");
        const DamagedDbStick stick(scratch.path);
        CancellationToken token;
        const auto cancelAtTheCheck = [&token](const QString &status) {
            if (status == QStringLiteral("Checking the backups of that save (1 of 2 files)")) {
                token.cancel();
            }
        };
        SaveContext ctx(token, application::NullProgressReporter::instance(), cancelAtTheCheck,
                        seabass::gui::pathToQString(stick.saved.pioneer), {});
        const auto change = std::make_shared<RestoreBackupsChange>(stick.backups);
        if (carryOn) {
            change->keepWrittenTimes();
        }
        const SaveLoopResult result = runSaveLoop({change}, ctx);
        if (!token.cancelled() || !result.error.contains(QStringLiteral("cancelled while it checked the stick"))
            || result.error.contains(QStringLiteral("Undo Last Save")) == carryOn
            || !stick.untouched(scratch.path)) {
            std::cerr << "FAILED: an undo cancelled while it checks the backups: \"" << read(stick.db) << "\" "
                      << result.error.toStdString() << std::endl;
            return 1;
        }
    }
    std::cout << "case 24 (cancelled while the backups are checked: nothing replaced) OK\n";

    // 25. Backups in two folders, which no save makes: one store can't check
    //     both, and that is said, not that a backup is missing.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_two_folders");
        DamagedDbStick stick(scratch.path);
        const fs::path other = scratch.path / "Seabass" / "other";
        const std::string id = FilesystemBackupStore(seabass::pathToUtf8(other)).backup({seabass::pathToUtf8(stick.saved.pdb)}, "elsewhere").id;
        stick.backups.front() = {seabass::gui::pathToQString(other), QString::fromStdString(id)};
        const SaveLoopResult result = runUndo(stick.saved.pioneer, stick.backups);
        if (!result.error.contains(QStringLiteral("are in more than one folder")) || !stick.untouched(scratch.path)) {
            std::cerr << "FAILED: an undo of backups in two folders: \"" << read(stick.db) << "\" " << result.error.toStdString()
                      << std::endl;
            return 1;
        }
    }
    std::cout << "case 25 (backups in two folders: refused, and said why) OK\n";

    // 26. After a cut-off save, export.pdb stops reading when the undo makes
    //     its own copy of it, the newer backup being back already: not
    //     replaced, and the newer one's file goes back too. Any other undo
    //     goes on over it, as before (#295), and says it stopped reading on
    //     the way (#540).
    for (const bool afterCutOff : {true, false}) {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_damaged_at_the_copy");
        const SavedStick saved(scratch.path);
        const auto runOnce = [&](const seabass::gui::UndoAsked &yes) {
            CancellationToken token;
            SaveContext ctx(token, application::NullProgressReporter::instance(), {},
                            seabass::gui::pathToQString(saved.pioneer), {});
            const auto change = std::make_shared<RestoreBackupsChange>(saved.backups);
            if (afterCutOff) {
                change->compareAfterCutOff({}, false);
                change->allowOver(yes);
            }
            return runSaveLoop({change}, ctx);
        };
        if (!afterCutOff) {
            // On FAT the time of a file just written can't tell a write yet,
            // and what doesn't read then isn't replaced (#517).
            fs::last_write_time(saved.pdb, fs::file_time_type::clock::now() - std::chrono::minutes(1));
        }
        // Nothing tells what that save wrote, so both files are asked about.
        const seabass::gui::UndoAsked yes = afterCutOff ? runOnce({}).undoAsk : seabass::gui::UndoAsked{};
        seabass::infrastructure::readStopsAtForTesting() = [&](const std::string &path) -> std::optional<std::size_t> {
            const bool bad = path == seabass::pathToUtf8(saved.pdb) && read(saved.pdb) == "pdb-after" && read(saved.anlz) == "anlz-before";
            return bad ? std::optional<std::size_t>(3) : std::nullopt;
        };
        const SaveLoopResult result = runOnce(yes);
        seabass::infrastructure::readStopsAtForTesting() = nullptr;
        const bool right = afterCutOff
            ? yes.size() == 2 && read(saved.pdb) == "pdb-after" && read(saved.anlz) == "anlz-after"
                && result.error.contains(QStringLiteral("Seabass can't read the rekordbox library any more. Nothing it had "
                                                        "restored was kept. Press Undo Last Save again"))
            : result.error.isEmpty() && read(saved.pdb) == "pdb-before" && read(saved.anlz) == "anlz-before"
                && result.notes.join(QLatin1Char(' ')).contains(QStringLiteral("Seabass couldn't read the rekordbox library any "
                                                                               "more while undoing"));
        if (!right) {
            std::cerr << "FAILED: a file damaged at the undo's own copy of it, " << (afterCutOff ? "" : "not ")
                      << "after a cut-off save: \"" << read(saved.pdb) << "\" \"" << read(saved.anlz) << "\" "
                      << result.error.toStdString() << std::endl;
            return 1;
        }
    }
    std::cout << "case 26 (a file that is damaged by the time the undo copies it) OK\n";

    // 27. An undo of many files says how far it is while it puts them back,
    //     to the page and to the save's watchdog, not only once the last is
    //     back (#482): on a slow stick thousands of files took minutes of
    //     silence, and the watchdog called that stuck.
    {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_says_how_far");
        const fs::path pioneer = scratch.path / "PIONEER";
        const fs::path backupDir = scratch.path / "Seabass" / "backups";
        constexpr std::size_t Files = 30;
        std::vector<fs::path> files;
        std::vector<std::string> paths;
        for (std::size_t i = 0; i < Files; ++i) {
            files.push_back(pioneer / "USBANLZ" / "P001" / ("ANLZ" + std::to_string(1000 + i) + ".DAT"));
            write(files.back(), "before");
            paths.push_back(seabass::pathToUtf8(files.back()));
        }
        const std::string id = FilesystemBackupStore(seabass::pathToUtf8(backupDir)).backup(paths, "unused-files").id;
        for (const fs::path &file : files) {
            write(file, "after");
        }
        const auto back = [&] {
            return static_cast<std::size_t>(
                std::count_if(files.begin(), files.end(), [](const fs::path &file) { return read(file) == "before"; }));
        };
        save_activity::Scope activity;
        std::vector<std::pair<QString, std::size_t>> said;  // the status, and how many files were back then
        QString watchdogSaw;
        CancellationToken token;
        const auto status = [&](const QString &text) {
            if (text.startsWith(QStringLiteral("Putting back file"))) {
                said.emplace_back(text, back());
                if (watchdogSaw.isEmpty()) {
                    watchdogSaw = save_activity::snapshot();
                }
            }
        };
        SaveContext ctx(token, application::NullProgressReporter::instance(), status,
                        seabass::gui::pathToQString(pioneer), {});
        const SaveLoopResult result = runSaveLoop(
            {std::make_shared<RestoreBackupsChange>(
                std::vector<UndoableBackup>{{seabass::gui::pathToQString(backupDir), QString::fromStdString(id)}})},
            ctx);
        const QString first = QStringLiteral("Putting back file 1 of %1").arg(Files);
        const QString last = QStringLiteral("Putting back file %1 of %1").arg(Files);
        if (!result.error.isEmpty() || back() != Files || said.size() < 2 || said.front() != std::make_pair(first, std::size_t{1})
            || said.back() != std::make_pair(last, Files) || !watchdogSaw.contains(first)) {
            std::cerr << "FAILED: an undo of many files says how far it is: " << said.size() << " said, first \""
                      << (said.empty() ? std::string() : said.front().first.toStdString()) << "\" with "
                      << (said.empty() ? 0 : said.front().second) << " back, the watchdog saw \""
                      << watchdogSaw.toStdString() << "\" " << result.error.toStdString() << std::endl;
            return 1;
        }
    }
    std::cout << "case 27 (an undo of many files says how far it is while it puts them back) OK\n";

    // 28. A damaged file is asked about only once the rest of the stick is
    //     read, the backup whole among it, which can take a while: that is
    //     said (#527). After a cut-off save, and after one that finished.
    //     After a finished save this reaches the new path only through the
    //     test's hook: the first check reads export.pdb whole, and real damage
    //     in it would be found there and go the way of #519. The hook is not
    //     asked for a file the fingerprint reads whole (undo_fingerprint.cpp),
    //     so export.pdb passes that check here and only the undo's own copy of
    //     it finds the damage. On a stick that copy finds it in a database
    //     known by its first page or a song known by its ends (carry on, 35t).
    for (const bool afterCutOff : {true, false}) {
        const std::string what = std::string("case 28, ") + (afterCutOff ? "after a cut-off save" : "after a finished save");
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_rest_of_stick_said");
        const SavedStick saved(scratch.path);
        // A time that tells a write by now (#517), so nothing waits.
        for (const fs::path &file : {saved.pdb, saved.anlz}) {
            fs::last_write_time(file, fs::file_time_type::clock::now() - std::chrono::minutes(1));
        }
        seabass::gui::UndoFingerprints after;
        for (const fs::path &file : {saved.pdb, saved.anlz}) {
            after[application::normalizedPathKey(seabass::pathToUtf8(file))] = seabass::infrastructure::undoFingerprintOf(file);
        }
        auto change = std::make_shared<RestoreBackupsChange>(saved.backups, afterCutOff ? std::nullopt : std::optional(after),
                                                             QStringLiteral("USB Stick T"));
        if (afterCutOff) {
            change->compareAfterCutOff({}, false);
        }
        seabass::infrastructure::readStopsAtForTesting() = [&](const std::string &path) -> std::optional<std::size_t> {
            return pathFromUtf8(path) == saved.pdb ? std::optional<std::size_t>(3) : std::nullopt;
        };
        std::mutex saidLock;
        QStringList said;
        CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), [&](const QString &text) {
            const std::lock_guard<std::mutex> lock(saidLock);
            said << text;
        }, seabass::gui::pathToQString(saved.pioneer), {});
        const SaveLoopResult result = runSaveLoop({change}, ctx);
        seabass::infrastructure::readStopsAtForTesting() = nullptr;
        const QString status = QStringLiteral("Checking that the rest of the stick can be read");
        if (result.undoAsk.empty() || !said.contains(status) || read(saved.pdb) != "pdb-after" || read(saved.anlz) != "anlz-after") {
            std::cerr << "FAILED: " << what << ": asked about " << result.undoAsk.size() << ", said \""
                      << said.join(QStringLiteral("\", \"")).toStdString() << "\": " << result.error.toStdString() << std::endl;
            return 1;
        }
        std::cout << what << ": " << result.error.toStdString() << "\n";
    }
    std::cout << "case 28 (the rest of the stick is read before a damaged file is asked about: said) OK\n";

    // 29. A file that reads when the undo copies it aside, and stops reading
    //     while the undo puts files back: the analysis file's backup is put
    //     back first, export.pdb's second (#540). The undo goes on over it and
    //     says so in a note of its own, never in the one about files damaged
    //     from the start, and never for a file another program holds or a
    //     stick that went.
    {
        const QString wentBad = QStringLiteral(
            "Seabass couldn't read the rekordbox library any more while undoing, so it couldn't keep a copy of it. The "
            "undo went on, and everything is as it was before that save. The stick may be failing: copy your music off "
            "it and use another one.");
        // On FAT the time of a file just written can't tell a write yet (#517).
        const auto aMinuteAgo = [](const std::vector<fs::path> &files) {
            for (const fs::path &file : files) {
                fs::last_write_time(file, fs::file_time_type::clock::now() - std::chrono::minutes(1));
            }
        };
        const auto notesOf = [](const SaveLoopResult &result) { return result.notes.join(QLatin1Char(' ')); };

        // After a finished save, with what the save left to compare with.
        {
            const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_went_bad_finished");
            const SavedStick saved(scratch.path);
            aMinuteAgo({saved.pdb, saved.anlz});
            seabass::gui::UndoFingerprints after;
            for (const fs::path &file : {saved.pdb, saved.anlz}) {
                after[application::normalizedPathKey(seabass::pathToUtf8(file))] = seabass::infrastructure::undoFingerprintOf(file);
            }
            const auto change = std::make_shared<RestoreBackupsChange>(saved.backups, after, QStringLiteral("USB Stick T"));
            seabass::infrastructure::readStopsAtForTesting() = [&](const std::string &path) -> std::optional<std::size_t> {
                const bool bad = pathFromUtf8(path) == saved.pdb && read(saved.pdb) == "pdb-after" && read(saved.anlz) == "anlz-before";
                return bad ? std::optional<std::size_t>(3) : std::nullopt;
            };
            CancellationToken token;
            SaveContext ctx(token, application::NullProgressReporter::instance(), {}, seabass::gui::pathToQString(saved.pioneer), {});
            const SaveLoopResult result = runSaveLoop({change}, ctx);
            seabass::infrastructure::readStopsAtForTesting() = nullptr;
            if (!result.error.isEmpty() || read(saved.pdb) != "pdb-before" || read(saved.anlz) != "anlz-before"
                || !notesOf(result).contains(wentBad) || notesOf(result).contains(QStringLiteral("damaged on the stick"))) {
                std::cerr << "FAILED: case 29, after a finished save: \"" << read(saved.pdb) << "\" \"" << read(saved.anlz)
                          << "\" error: " << result.error.toStdString() << " notes: " << notesOf(result).toStdString() << std::endl;
                return 1;
            }
        }

        // One damaged from the start and one that goes bad: each in its own note.
        {
            const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_went_bad_and_damaged");
            const SavedStick saved(scratch.path);
            aMinuteAgo({saved.pdb, saved.anlz});
            seabass::infrastructure::readStopsAtForTesting() = [&](const std::string &path) -> std::optional<std::size_t> {
                const bool anlzBad = pathFromUtf8(path) == saved.anlz && read(saved.anlz) == "anlz-after";
                const bool pdbBad = pathFromUtf8(path) == saved.pdb && read(saved.pdb) == "pdb-after" && read(saved.anlz) == "anlz-before";
                return anlzBad || pdbBad ? std::optional<std::size_t>(3) : std::nullopt;
            };
            const SaveLoopResult result = runUndo(saved);
            seabass::infrastructure::readStopsAtForTesting() = nullptr;
            const QStringList notes = result.notes;
            const auto noteWith = [&notes](const QString &text) {
                for (const QString &note : notes) {
                    if (note.contains(text)) {
                        return note;
                    }
                }
                return QString();
            };
            const QString fromStart = noteWith(QStringLiteral("damaged on the stick"));
            const QString onTheWay = noteWith(QStringLiteral("while undoing"));
            if (!result.error.isEmpty() || read(saved.pdb) != "pdb-before" || read(saved.anlz) != "anlz-before"
                || !fromStart.contains(QStringLiteral("One file was damaged on the stick (ANLZ0000.EXT)"))
                || fromStart.contains(QStringLiteral("export.pdb")) || onTheWay != wentBad) {
                std::cerr << "FAILED: case 29, one damaged from the start and one on the way: error: " << result.error.toStdString()
                          << " notes: " << notesOf(result).toStdString() << std::endl;
                return 1;
            }
        }

        // A database with its log: named once, as the library, the log only in the stick's log.
        {
            const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_went_bad_db");
            const SavedStick saved(scratch.path);
            const fs::path db = scratch.path / "Engine Library" / "Database2" / "m.db";
            const fs::path wal = pathFromUtf8(seabass::pathToUtf8(db) + "-wal");
            const fs::path backupDir = scratch.path / "Seabass" / "backups";
            write(db, "db-before");
            write(wal, "wal-before");
            const std::string id = FilesystemBackupStore(seabass::pathToUtf8(backupDir))
                                       .backup({seabass::pathToUtf8(db), seabass::pathToUtf8(wal)}, "engine-save")
                                       .id;
            write(db, "db-after");
            write(wal, "wal-after");
            aMinuteAgo({saved.pdb, saved.anlz, db, wal});
            // m.db's backup second, after the analysis file's.
            const std::vector<UndoableBackup> backups = {{seabass::gui::pathToQString(backupDir), QString::fromStdString(id)},
                                                         saved.backups.back()};
            seabass::infrastructure::readStopsAtForTesting() = [&](const std::string &path) -> std::optional<std::size_t> {
                const bool bad = pathFromUtf8(path) == db && read(db) == "db-after" && read(saved.anlz) == "anlz-before";
                return bad ? std::optional<std::size_t>(3) : std::nullopt;
            };
            const SaveLoopResult result = runUndo(saved.pioneer, backups);
            seabass::infrastructure::readStopsAtForTesting() = nullptr;
            const QString notes = notesOf(result);
            const QString once = QStringLiteral("Seabass couldn't read the Engine library any more while undoing, so it couldn't "
                                                "keep a copy of it.");
            if (!result.error.isEmpty() || read(db) != "db-before" || notes.count(once) != 1 || notes.contains(QStringLiteral("m.db-wal"))
                || notes.contains(QStringLiteral("damaged on the stick"))) {
                std::cerr << "FAILED: case 29, a database with its log: \"" << read(db) << "\" error: " << result.error.toStdString()
                          << " notes: " << notes.toStdString() << std::endl;
                return 1;
            }
        }

        // A file the save added, which the undo removes: nothing is put back
        // in its place, and the note doesn't say that anything was. An
        // analysis file is named as the library it belongs to.
        {
            const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_went_bad_added");
            const SavedStick saved(scratch.path);
            const fs::path backupDir = scratch.path / "Seabass" / "backups";
            const fs::path added = saved.pioneer / "USBANLZ" / "P009" / "ANLZ0000.2EX";
            FilesystemBackupStore store(seabass::pathToUtf8(backupDir));
            const std::string madeRecord = store.backup({}, "analyse-again").id;
            store.recordAbsent(madeRecord, {seabass::pathToUtf8(added)});
            write(added, "added-after");
            aMinuteAgo({saved.pdb, saved.anlz, added});
            // The added file's record second, after the analysis file's.
            const std::vector<UndoableBackup> backups = {{seabass::gui::pathToQString(backupDir), QString::fromStdString(madeRecord)},
                                                         saved.backups.back()};
            seabass::infrastructure::readStopsAtForTesting() = [&](const std::string &path) -> std::optional<std::size_t> {
                const bool bad = pathFromUtf8(path) == added && read(saved.anlz) == "anlz-before";
                return bad ? std::optional<std::size_t>(3) : std::nullopt;
            };
            const SaveLoopResult result = runUndo(saved.pioneer, backups);
            seabass::infrastructure::readStopsAtForTesting() = nullptr;
            const QString notes = notesOf(result);
            const QString expected = QStringLiteral(
                "Seabass couldn't read the rekordbox library any more while undoing, so it couldn't keep a copy of it. The undo "
                "went on, and everything is as it was before that save.");
            if (!result.error.isEmpty() || fs::exists(added) || read(saved.anlz) != "anlz-before" || !notes.contains(expected)
                || notes.contains(QStringLiteral("put back")) || notes.contains(QStringLiteral("damaged on the stick"))) {
                std::cerr << "FAILED: case 29, a file the save added: there " << fs::exists(added) << " error: "
                          << result.error.toStdString() << " notes: " << notes.toStdString() << std::endl;
                return 1;
            }
        }

        // Held by another program, or the stick went, while the undo puts
        // files back: not damage, so never this note.
        for (const bool pulled : {false, true}) {
            const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_went_bad_not_damage");
            const SavedStick saved(scratch.path);
            aMinuteAgo({saved.pdb, saved.anlz});
            const fs::path away = scratch.path / "PIONEER-gone";
            std::atomic<bool> gone{false};
            if (pulled) {
                // export.pdb stops reading with the stick: once the analysis file is back, its folder goes.
                seabass::infrastructure::readStopsAtForTesting() = [&](const std::string &path) -> std::optional<std::size_t> {
                    if (pathFromUtf8(path) == saved.pdb && !gone && fs::exists(saved.anlz) && read(saved.anlz) == "anlz-before") {
                        gone = true;
                        fs::rename(saved.pioneer, away);
                    }
                    return std::nullopt;
                };
            } else {
                seabass::infrastructure::fileIsUnreadableForTesting() = [&](const std::string &path) {
                    return pathFromUtf8(path) == saved.pdb && fs::exists(saved.anlz) && read(saved.anlz) == "anlz-before";
                };
            }
            const SaveLoopResult result = runUndo(saved);
            seabass::infrastructure::readStopsAtForTesting() = nullptr;
            seabass::infrastructure::fileIsUnreadableForTesting() = nullptr;
            if (notesOf(result).contains(QStringLiteral("while undoing")) || result.error.contains(QStringLiteral("while undoing"))
                || (pulled && !gone)) {
                std::cerr << "FAILED: case 29, " << (pulled ? "a stick that went" : "a file another program holds")
                          << " is not damage: error: " << result.error.toStdString() << " notes: " << notesOf(result).toStdString()
                          << std::endl;
                return 1;
            }
            std::cout << "case 29, " << (pulled ? "a stick that went" : "a file another program holds") << ": "
                      << result.error.toStdString() << "\n";
        }
    }
    std::cout << "case 29 (a file that goes bad while the undo puts files back: it goes on and says so apart) OK\n";

    // 30. Another program writes the library right after the undo put m.db
    //     back: the log beside it, or m.db itself. The undo stops with that
    //     left as it is, and the other library goes back (#584). A log with
    //     nothing in it, as a program that only reads leaves one, goes.
    {
        enum class When { BeforeTheLook, AtTheWal, AtTheJournal };
        const std::string hot("\xd9\xd5\x05\xf9\x20\xa1\x63\xd7 theirs");
        struct Write {
            const char *suffix;
            When when;
            std::string text;
        };
        bool wentOver = false;
        for (const Write &theirs : {Write{"-wal", When::BeforeTheLook, "their log"}, Write{"-journal", When::BeforeTheLook, hot},
                                    Write{"", When::BeforeTheLook, "db-theirs"}, Write{"-wal", When::AtTheWal, "their log"},
                                    Write{"-journal", When::AtTheWal, hot}, Write{"-journal", When::AtTheJournal, hot},
                                    Write{"-wal", When::BeforeTheLook, ""}, Write{"-journal", When::BeforeTheLook, std::string(512, '\0')}}) {
            const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_log_after");
            const SavedStick saved(scratch.path);
            const fs::path db = scratch.path / "Engine Library" / "Database2" / "m.db";
            const fs::path file = pathFromUtf8(seabass::pathToUtf8(db) + theirs.suffix);
            const fs::path backupDir = scratch.path / "Seabass" / "backups";
            write(db, "db-before");
            const std::string id = FilesystemBackupStore(seabass::pathToUtf8(backupDir)).backup({seabass::pathToUtf8(db)}, "engine-save").id;
            write(db, "db-after!");
            for (const fs::path &one : {db, saved.pdb}) {
                fs::last_write_time(one, fs::file_time_type::clock::now() - std::chrono::minutes(1));
            }
            bool written = false;
            const auto writeOnce = [&] {
                if (!std::exchange(written, true)) {
                    write(file, theirs.text);
                }
            };
            if (theirs.when == When::BeforeTheLook) {
                seabass::infrastructure::fileTimeHooksForTesting() = {[&](const fs::path &asked, fs::file_time_type real) {
                    if (!written && asked.filename() == "m.db" && read(db) == "db-before") {
                        writeOnce();
                        return theirs.suffix[0] == '\0' ? seabass::infrastructure::lastWriteTime(db) : real;
                    }
                    return real;
                }, {}};
            }
            FilesystemBackupStore::setBeforeRemovalForTesting([&](const std::string &target) {
                if (theirs.when != When::BeforeTheLook && target.ends_with(theirs.when == When::AtTheWal ? "m.db-wal" : "m.db-journal")) {
                    writeOnce();
                }
            });
            // The newest first: export.pdb, then m.db.
            const SaveLoopResult result =
                runUndo(saved.pioneer, {{seabass::gui::pathToQString(backupDir), QString::fromStdString(id)},
                                        {seabass::gui::pathToQString(backupDir), QString::fromStdString(saved.pdbRecord)}});
            FilesystemBackupStore::setBeforeRemovalForTesting(nullptr);
            seabass::infrastructure::fileTimeHooksForTesting() = {};
            const bool nothingInIt = !seabass::infrastructure::sidecarHasContent(file) && theirs.suffix[0] != '\0' && theirs.text != "their log"
                && theirs.text != hot;
            const std::string what = "case 30, " + (theirs.suffix[0] == '\0' ? std::string("m.db") : "m.db" + std::string(theirs.suffix))
                + (theirs.when == When::BeforeTheLook ? " before the look" : theirs.when == When::AtTheWal ? " as the -wal goes" : " as the -journal goes")
                + (nothingInIt ? ", nothing in it" : "");
            const bool asMeant = nothingInIt
                ? result.error.isEmpty() && !fs::exists(file) && read(db) == "db-before" && read(saved.pdb) == "pdb-before"
                : fs::exists(file) && read(file) == theirs.text && read(saved.pdb) == "pdb-after"
                    && result.error.contains(QStringLiteral("the Engine library could not be put back: another program changed it"));
            if (!written || !asMeant) {
                std::cerr << "FAILED: " << what << ": written " << written << ", there " << fs::exists(file) << ", m.db \"" << read(db)
                          << "\", export.pdb \"" << read(saved.pdb) << "\": " << result.error.toStdString() << std::endl;
                wentOver = true;
                continue;
            }
            std::cout << what << " OK\n";
        }
        if (wentOver) {
            return 1;
        }
    }
    std::cout << "case 30 (a library written right after the undo put it back) OK\n";

    // 30b. A virus scanner has m.db as what lies beside it is to go: that is
    //      waited for, as at the replace (#584).
    for (const std::string side : {"-wal", "-shm", "-journal"}) {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_scanned_after");
        const SavedStick saved(scratch.path);
        const fs::path db = scratch.path / "Engine Library" / "Database2" / "m.db";
        const fs::path backupDir = scratch.path / "Seabass" / "backups";
        write(db, "db-before");
        const std::string id = FilesystemBackupStore(seabass::pathToUtf8(backupDir)).backup({seabass::pathToUtf8(db)}, "engine-save").id;
        write(db, "db-after!");
        const fs::path beside = pathFromUtf8(seabass::pathToUtf8(db) + side);
        using Clock = std::chrono::steady_clock;
        std::optional<Clock::time_point> until;
        const auto putThere = [&] { write(beside, side == "-wal" ? std::string() : std::string(512, '\0')); };
        // A journal is looked at with m.db, so it is there by then. Not
        // before the undo, which may take it along with the database.
        if (side == "-journal") {
            seabass::infrastructure::fileTimeHooksForTesting() = {[&](const fs::path &asked, fs::file_time_type real) {
                if (asked.filename() == "m.db" && !fs::exists(beside) && !until && read(db) == "db-before") {
                    putThere();
                }
                return real;
            }, {}};
        }
        FilesystemBackupStore::setBeforeRemovalForTesting([&](const std::string &target) {
            if (!until && target == seabass::pathToUtf8(beside)) {
                if (side != "-journal") {
                    putThere();
                }
                if (fs::exists(beside)) {
                    until = Clock::now() + std::chrono::milliseconds(200);
                }
            }
        });
        const auto held = [&](const std::string &file) {
            return until && file == seabass::pathToUtf8(db) && Clock::now() < *until;
        };
        seabass::infrastructure::fileIsUnreadableForTesting() = held;
        seabass::infrastructure::fileIsOpenForTesting() = held;
        const SaveLoopResult result = runUndo(saved.pioneer, {{seabass::gui::pathToQString(backupDir), QString::fromStdString(id)}});
        seabass::infrastructure::fileIsUnreadableForTesting() = nullptr;
        seabass::infrastructure::fileIsOpenForTesting() = nullptr;
        FilesystemBackupStore::setBeforeRemovalForTesting(nullptr);
        seabass::infrastructure::fileTimeHooksForTesting() = {};
        if (!until || !result.error.isEmpty() || read(db) != "db-before" || fs::exists(beside)) {
            std::cerr << "FAILED: case 30b, " << side << ": held " << until.has_value() << ", there " << fs::exists(beside) << ", m.db \""
                      << read(db) << "\": " << result.error.toStdString() << std::endl;
            return 1;
        }
    }
    std::cout << "case 30b (a library a virus scanner has as the files beside it go) OK\n";

    // 32. The stick does not take the undo's own note. After a save that
    //     finished no note names its backups: nothing is changed, as an undo
    //     cut off would not be offered again. After a cut-off save the note
    //     that is there names them all, and the undo goes on (#591). So does
    //     what Carry On puts back first.
    for (const std::string what : {"finished", "finished, full", "finished, damaged", "another save's", "one of two", "cut off",
                                   "put back first", "put back first, full"}) {
        const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_without_its_note");
        const bool damagedToo = what == "finished, damaged";
        const std::unique_ptr<DamagedDbStick> damaged = damagedToo ? std::make_unique<DamagedDbStick>(scratch.path) : nullptr;
        const std::unique_ptr<SavedStick> whole = damagedToo ? nullptr : std::make_unique<SavedStick>(scratch.path);
        const SavedStick &saved = damagedToo ? damaged->saved : *whole;
        const std::vector<UndoableBackup> &backups = damagedToo ? damaged->backups : saved.backups;
        const std::string backupDir = seabass::pathToUtf8(scratch.path / "Seabass" / "backups");
        namespace backup = seabass::infrastructure::backup;
        std::vector<std::string> noted;
        if (what == "another save's") {
            noted = {"20200101T000000-another"};
        } else if (what == "one of two") {
            noted = {saved.pdbRecord};
        } else if (what == "cut off" || what == "put back first") {
            noted = {saved.pdbRecord, saved.anlzRecord};
        }
        if (!noted.empty() && !backup::noteSaveInProgress(backupDir, noted)) {
            std::cerr << "FAILED: case 32, " << what << ": the note could not be planted" << std::endl;
            return 1;
        }
        const int why = what.ends_with(", full") ? ENOSPC : EIO;
        const bool forCarryOn = what.starts_with("put back first");
        int refused = 0;
        seabass::infrastructure::setDurableStepFailureForTests(
            [&](const std::string &path, seabass::infrastructure::DurableStep) {
                if (path.find(".save-in-progress") == std::string::npos) {
                    return 0;
                }
                ++refused;
                return why;
            });
        const SaveLoopResult result = [&] {
            if (!forCarryOn) {
                return runUndo(saved.pioneer, backups);
            }
            CancellationToken token;
            SaveContext ctx(token, application::NullProgressReporter::instance(), {}, seabass::gui::pathToQString(saved.pioneer), {});
            const auto restore = std::make_shared<RestoreBackupsChange>(backups);
            restore->keepWrittenTimes();
            return runSaveLoop({restore}, ctx);
        }();
        seabass::infrastructure::setDurableStepFailureForTests(nullptr);
        const bool goesOn = what == "cut off" || what == "put back first";
        const bool pdbAsMeant = read(saved.pdb) == (goesOn ? "pdb-before" : "pdb-after");
        const bool anlzAsMeant = read(saved.anlz) == (goesOn ? "anlz-before" : "anlz-after");
        const bool dbAsMeant = !damaged || damaged->untouched(scratch.path);
        const bool said = goesOn ? result.error.isEmpty()
            : forCarryOn         ? result.undoStickFull && result.error.contains(QStringLiteral("stick, which is full. Nothing was changed"))
                                 : result.error.contains(QStringLiteral("Nothing was changed"))
                && result.error.contains(QStringLiteral("then press Undo Last Save again"))
                && result.error.contains(why == ENOSPC ? QStringLiteral("Make room on the stick")
                                                       : QStringLiteral("Check that the stick can be written to"));
        // What is noted stays, for the save it is of.
        const bool noteAsMeant = goesOn || backup::interruptedSaveRecords(backupDir) == noted;
        std::cout << "case 32, " << what << ": " << result.error.toStdString() << "\n";
        if (refused == 0 || !pdbAsMeant || !anlzAsMeant || !dbAsMeant || !said || !noteAsMeant
            || (!goesOn && !keptBeforeTheUndo(scratch.path).empty())) {
            std::cerr << "FAILED: case 32, " << what << ": the note refused " << refused << " times, export.pdb \"" << read(saved.pdb)
                      << "\", ANLZ0000.EXT \"" << read(saved.anlz) << "\", note as meant " << noteAsMeant << ": "
                      << result.error.toStdString() << std::endl;
            return 1;
        }
        if (what == "finished") {
            // The stick takes it again: the same undo goes through.
            const SaveLoopResult again = runUndo(saved);
            if (!again.error.isEmpty() || read(saved.pdb) != "pdb-before" || read(saved.anlz) != "anlz-before") {
                std::cerr << "FAILED: case 32, pressed again: " << again.error.toStdString() << std::endl;
                return 1;
            }
        }
    }
    std::cout << "case 32 (an undo whose own note the stick does not take) OK\n";

    // 31. Another program writes an analysis file, a cover or a song once the
    //     undo has put its first file back (#585): what it wrote stays, the
    //     undo stops and says which, and takes back what it had put back. Also
    //     a song the save created, which the undo removes, written then or
    //     right before the removal; and a file in two backups of one undo,
    //     which is Seabass's own work the second time.
    {
        bool wentOver = false;
        const fs::path analysis = fs::path("PIONEER") / "USBANLZ" / "P002" / "ANLZ0000.DAT";
        const fs::path cover = fs::path("PIONEER") / "Artwork" / "00001" / "a1.jpg";
        const fs::path song = fs::path("Contents") / "Artist" / "song.mp3";
        struct Case {
            const char *what;
            fs::path file;
            bool created;
            bool atTheRemoval;
            bool twice;
            bool ahead = false;
        };
        for (const Case &one : {Case{"an analysis file", analysis, false, false, false}, Case{"a cover", cover, false, false, false},
                                Case{"a song", song, false, false, false}, Case{"a song the save created", song, true, false, false},
                                Case{"a song the save created, at its removal", song, true, true, false},
                                Case{"an analysis file in two backups", analysis, false, false, true},
                                Case{"an analysis file with a time ahead of the clock", analysis, false, false, false, true}}) {
            const ScratchStick scratch(seabass::testing::scratchRoot() / "seabass_undo_others_later");
            const SavedStick saved(scratch.path);
            const fs::path backupDir = scratch.path / "Seabass" / "backups";
            const fs::path file = scratch.path / one.file;
            FilesystemBackupStore store(seabass::pathToUtf8(backupDir));
            fs::create_directories(file.parent_path());
            std::vector<UndoableBackup> backups;
            const auto addRecord = [&](const char *now, const char *then) {
                if (one.created) {
                    backups.push_back({seabass::gui::pathToQString(backupDir),
                                       QString::fromStdString(store.backup({}, "created", {seabass::pathToUtf8(file)}).id)});
                } else {
                    write(file, now);
                    backups.push_back({seabass::gui::pathToQString(backupDir),
                                       QString::fromStdString(store.backup({seabass::pathToUtf8(file)}, "one-more").id)});
                }
                write(file, then);
            };
            addRecord("before", "after");
            if (one.twice) {
                addRecord("after", "after that");
            }
            // The newest first: ANLZ0000.EXT, then this one.
            backups.push_back(saved.backups.back());
            if (one.created) {
                // As an import has it: a library its save did not back up is
                // looked into (#640), and this one does not read.
                backups.insert(backups.begin(), saved.backups.front());
            }
            fs::last_write_time(file, fs::file_time_type::clock::now()
                                          + (one.ahead ? std::chrono::minutes(24 * 60) : -std::chrono::minutes(1)));
            bool wrote = false;
            const auto writeOnce = [&] {
                if (!std::exchange(wrote, true) && !one.twice) {
                    write(file, "theirs, saved meanwhile");
                }
            };
            FilesystemBackupStore::setBeforeRemoveEntryForTesting([&](const std::string &target) {
                if (one.atTheRemoval && target == seabass::pathToUtf8(file)) {
                    writeOnce();
                }
            });
            CancellationToken token;
            SaveContext ctx(token, application::NullProgressReporter::instance(), [&](const QString &text) {
                if (!one.atTheRemoval && text.startsWith(QStringLiteral("Putting back file"))) {
                    writeOnce();
                }
            }, seabass::gui::pathToQString(saved.pioneer), {});
            const SaveLoopResult result = runSaveLoop({std::make_shared<RestoreBackupsChange>(backups)}, ctx);
            FilesystemBackupStore::setBeforeRemoveEntryForTesting(nullptr);
            const bool asMeant = one.twice
                ? result.error.isEmpty() && read(file) == "before" && read(saved.anlz) == "anlz-before"
                : fs::exists(file) && read(file) == "theirs, saved meanwhile" && read(saved.anlz) == "anlz-after"
                    && result.error.contains(QStringLiteral("another program changed it"));
            std::cout << "case 31, " << one.what << (asMeant && wrote ? " OK: " : " NOT: ") << result.error.toStdString() << "\n";
            if (!wrote || !asMeant) {
                std::cerr << "FAILED: case 31, " << one.what << ": wrote " << wrote << ", there " << fs::exists(file) << " \""
                          << (fs::exists(file) ? read(file) : std::string()) << "\", ANLZ0000.EXT \"" << read(saved.anlz)
                          << "\": " << result.error.toStdString() << std::endl;
                wentOver = true;
            }
        }
        if (wentOver) {
            return 1;
        }
    }
    std::cout << "case 31 (a song, a cover or an analysis file written while the undo puts others back is left alone) OK\n";

    std::cout << "restore_backups_change_test: all cases passed\n";
    return 0;
}
