// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #308: no writer makes folders where a stick was.
//
// A stick that was pulled has no root any more, and a writer that makes its folders with create_directories()
// makes the root again, at the mount point, with its files in it, on the computer's own disk; or, where the
// mount point stays (an fstab line, a stale empty folder), makes the stick's "Seabass" folder in it. One
// rule for every writer (paths::makeFolderOnStick): the root must be a stick root now, a folder that holds a
// library ("PIONEER" or "Engine Library") or is a mount of its own.
//
// - case 1: the rule itself: a root with a library, a root without any, a root that is gone, a folder that is not
//   on a stick (no root given).
// - case 2: the stick's operation log, the pending deletions list and the backup store make
//   nothing under a root that is gone, nor under a mount point that stays (no library in it), and still make
//   their folders on a stick that is there. (The write lock is shared with local stores and keeps
//   create_directories(): see the list in the commit that made this rule.)

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <system_error>

#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/cleanup/pending_deletion_manifest.hpp"
#include "infrastructure/logging/file_operation_log.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/stick_backup/restored_databases.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass::infrastructure;
using seabass::pathToUtf8;

namespace
{
void touch(const fs::path &file)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file) << "x";
}
}  // namespace

int main()
{
    const fs::path scratch = seabass::testing::scratchRoot() / "seabass_stick_folder_rule";
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch);

    // ---- 1. the rule --------------------------------------------------------
    {
        const fs::path withLibrary = scratch / "A";
        fs::create_directories(withLibrary / "PIONEER");
        assert(paths::isStickRoot(withLibrary, ec) && "a root with a rekordbox library");
        const fs::path withEngine = scratch / "B";
        fs::create_directories(withEngine / "Engine Library");
        assert(paths::isStickRoot(withEngine, ec) && "a root with an Engine library");
        const fs::path bare = scratch / "C";
        fs::create_directories(bare);
        assert(!paths::isStickRoot(bare, ec) && "an empty mount point that stayed is not a stick root");
        assert(!paths::isStickRoot(scratch / "gone", ec) && "a root that is gone");

        assert(paths::makeFolderOnStick(withLibrary / "Seabass" / "backups", withLibrary, ec) && fs::is_directory(withLibrary / "Seabass" / "backups"));
        assert(!paths::makeFolderOnStick(bare / "Seabass" / "backups", bare, ec) && ec == std::errc::no_such_device);
        assert(!fs::exists(bare / "Seabass") && "nothing is made in a mount point that stayed");
        assert(!paths::makeFolderOnStick(scratch / "gone" / "Seabass" / "backups", scratch / "gone", ec));
        assert(!fs::exists(scratch / "gone") && "nothing is made where the stick was");
        assert(paths::makeFolderOnStick(scratch / "not-a-stick" / "deep" / "folder", {}, ec) && "a folder that is not on a stick is made as ever");
        std::cout << "case 1 (the rule: a root with a library, one without, one that is gone, a path off the stick) OK\n";
    }

    // ---- 2. the writers --------------------------------------------------------
    for (const std::string &kind : {std::string("gone"), std::string("stays")}) {
        const fs::path root = scratch / ("stick-" + kind);
        if (kind == "stays") {
            fs::create_directories(root);  // the mount point, no library in it
        }
        const fs::path seabass = root / "Seabass";

        {
            logging::FileOperationLog log(pathToUtf8(paths::stickOperationLog(root)), pathToUtf8(root));
            log.record("wrote export.pdb");
        }
        assert(!fs::exists(seabass) && "the log made nothing on a stick that is not there");

        {
            cleanup::PendingDeletionManifest manifest(pathToUtf8(paths::stickPendingDeletions(root)), pathToUtf8(root));
            cleanup::PendingDeletion entry;
            entry.filePath = pathToUtf8(root / "Contents" / "a.mp3");
            bool told = false;
            try {
                manifest.append(entry);
            } catch (const std::exception &) {
                told = true;
            }
            assert(told && "an entry that cannot be recorded is told, not lost");
        }
        assert(!fs::exists(seabass) && "the pending deletions list made nothing on a stick that is not there");

        {
            backup::FilesystemBackupStore store(pathToUtf8(paths::stickBackupsDir(root)), pathToUtf8(root));
            touch(scratch / "outside" / "file.txt");
            bool told = false;
            try {
                store.backup({pathToUtf8(scratch / "outside" / "file.txt")}, "write");
            } catch (const std::exception &) {
                told = true;
            }
            assert(told && "a backup that cannot be made is told, and the save does not go on");
        }
        assert(!fs::exists(seabass) && "the backup store made nothing on a stick that is not there");

        std::cout << "case 2 (" << kind << ": log, pending deletions and backup store make nothing where the stick was) OK\n";
    }

    // The same writers on a stick that is there.
    {
        const fs::path root = scratch / "stick-there";
        fs::create_directories(root / "PIONEER");
        logging::FileOperationLog log(pathToUtf8(paths::stickOperationLog(root)), pathToUtf8(root));
        log.record("wrote export.pdb");
        assert(fs::exists(paths::stickOperationLog(root)));
        cleanup::PendingDeletionManifest manifest(pathToUtf8(paths::stickPendingDeletions(root)), pathToUtf8(root));
        cleanup::PendingDeletion entry;
        entry.filePath = pathToUtf8(root / "Contents" / "a.mp3");
        manifest.append(entry);
        assert(manifest.list().size() == 1);
        backup::FilesystemBackupStore store(pathToUtf8(paths::stickBackupsDir(root)), pathToUtf8(root));
        const auto record = store.backup({pathToUtf8(scratch / "outside" / "file.txt")}, "write");
        assert(!record.id.empty());
        std::cout << "case 3 (on a stick that is there they make their folders as before) OK\n";
    }

    // ---- 4. a restore makes the folders of the files it puts back only on a stick ----------------------------
    // The backup store's own restore (Undo, a save's rollback): the folder of a file that is to come back may
    // be gone with the library, and it is made again on a stick, but not in a mount point that stays.
    for (const bool onStick : {true, false}) {
        const fs::path root = scratch / (onStick ? "restore-stick" : "restore-mountpoint");
        fs::remove_all(root, ec);
        const fs::path file = root / "PIONEER" / "rekordbox" / "export.pdb";
        touch(file);
        backup::FilesystemBackupStore store(pathToUtf8(paths::stickBackupsDir(root)), pathToUtf8(root));
        const auto record = store.backup({pathToUtf8(file)}, "write");
        fs::remove_all(root / "PIONEER", ec);  // the library folder is gone: what Undo is to bring back
        if (onStick) {
            fs::create_directories(root / "Engine Library");  // the stick still holds a library
        }
        const bool restored = store.restore(record.id);
        if (onStick) {
            assert(restored && fs::exists(file) && "on a stick the folders of the restored file are made again");
        } else {
            if (fs::exists(root / "PIONEER")) {
                std::cerr << "the restore made folders in a mount point that stays\n";
            }
            assert(!restored && !fs::exists(root / "PIONEER") && "in a mount point that stays nothing is made");
        }
    }
    std::cout << "case 4 (a restore makes the folders of what it puts back on a stick only) OK\n";

    // ---- 5. the stick root of a backups folder, in any spelling of its end -------------------------------
    {
        const fs::path root = scratch / "spelling";
        const std::string backups = pathToUtf8(paths::stickBackupsDir(root));
        assert(backup::stickRootForBackupDir(backups) == pathToUtf8(root));
        assert(backup::stickRootForBackupDir(backups + "/") == pathToUtf8(root) && "a trailing separator is not another folder");
        assert(backup::stickRootForBackupDir(backups + "//") == pathToUtf8(root));
        assert(backup::stickRootForBackupDir(pathToUtf8(scratch / "elsewhere" / "backups")).empty() && "not spelled so: not known");
        std::cout << "case 5 (the stick root of a backups folder, a trailing separator too) OK\n";
    }

    // ---- 6. the record of the databases a restore wrote is made only on a stick ---------------------------
    {
        const fs::path mountPoint = scratch / "record-mountpoint";  // a mount point that stays: no library in it
        fs::create_directories(mountPoint);
        stick_backup::RestoredDatabases record;
        record["Engine Library/Database2/m.db"] = {"a", "b", {}, "c", "SOURCE"};
        assert(!stick_backup::writeRestoredDatabases(mountPoint, record, /*onStick=*/true) && "refused in a mount point that stays");
        assert(!fs::exists(mountPoint / "Seabass") && "and nothing is made there");
        assert(stick_backup::writeRestoredDatabases(mountPoint, record, /*onStick=*/false) && "a folder that is not a stick's is as ever");
        assert(fs::exists(mountPoint / "Seabass" / "restored-databases.tsv"));
        std::cout << "case 6 (the record of restored databases is made only on a stick) OK\n";
    }

    std::cout << "stick_folder_rule_test: all passed\n";
    return 0;
}
