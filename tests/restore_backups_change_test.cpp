// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Undo Last Save is all or nothing. A save makes one backup record per kind
// of change; if any record of that set is gone (seabass-cli --clean, or the
// space release), the undo must restore nothing and say which are missing,
// rather than restore the rest and report success.

#include <QString>
#include <QStringList>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

#if !defined(_WIN32)
#include <unistd.h>
#endif

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "gui/edit/changes/restore_backups_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/cleanup/pending_deletion_manifest.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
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

}  // namespace

int main()
{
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

    std::cout << "restore_backups_change_test: all cases passed\n";
    return 0;
}
