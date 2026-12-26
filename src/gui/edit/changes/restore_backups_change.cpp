// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/restore_backups_change.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <set>

#include "infrastructure/cleanup/pending_deletion_manifest.hpp"
#include "infrastructure/paths/seabass_paths.hpp"

#include <QStringList>

#include <string>
#include <vector>

#include "gui/edit/rekordbox_baseline_ledger.hpp"
#include "gui/edit/save_context.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/local/rekordbox_baseline_file.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::gui
{

namespace
{

FileMark markOf(const std::string &file)
{
    const std::filesystem::path path = pathFromUtf8(file);
    std::error_code ec;
    FileMark mark;
    mark.size = std::filesystem::file_size(path, ec);
    if (ec) {
        return {};
    }
    mark.written = std::filesystem::last_write_time(path, ec);
    // An empty log beside a database holds nothing: opening one to read it
    // may leave it there or take it away.
    mark.there = mark.size > 0 || !(file.ends_with("-wal") || file.ends_with("-journal"));
    return mark;
}

}  // namespace

FileMarks marksOf(const std::vector<UndoableBackup> &backups)
{
    FileMarks marks;
    const auto mark = [&](const std::string &file) {
        marks[file] = markOf(file);
        if (file.ends_with(".db")) {
            for (const char *log : {"-wal", "-journal"}) {
                marks[file + log] = markOf(file + log);
            }
        }
    };
    for (const UndoableBackup &backup : backups) {
        infrastructure::backup::FilesystemBackupStore store(backup.backupDir.toStdString());
        for (const application::BackupRecord &record : store.list()) {
            if (record.id == backup.id.toStdString()) {
                std::for_each(record.filePaths.begin(), record.filePaths.end(), mark);
                std::for_each(record.absentPaths.begin(), record.absentPaths.end(), mark);
            }
        }
    }
    return marks;
}

QStringList changedSince(const FileMarks &marks)
{
    QStringList libraries;
    int others = 0;
    for (const auto &[file, before] : marks) {
        const FileMark now = markOf(file);
        // FAT keeps times to two seconds, and a stick that was out reads
        // them back rounded.
        if (now.there == before.there
            && (!now.there
                || (now.size == before.size
                    && std::chrono::abs(now.written - before.written) <= std::chrono::seconds(2)))) {
            continue;
        }
        const std::string name = pathToUtf8(pathFromUtf8(file).filename());
        QString library;
        if (name.starts_with("export.pdb") || name.starts_with("exportExt.pdb")) {
            library = QStringLiteral("the rekordbox library");
        } else if (name.starts_with("exportLibrary.db")) {
            library = QStringLiteral("OneLibrary");
        } else if (pathToUtf8(pathFromUtf8(file).parent_path().filename()) == "Database2") {
            library = QStringLiteral("the Engine DJ library");
        }
        if (library.isEmpty()) {
            ++others;
        } else if (!libraries.contains(library)) {
            libraries << library;
        }
    }
    if (others > 0) {
        libraries << (others == 1 ? QStringLiteral("1 other file") : QStringLiteral("%1 other files").arg(others));
    }
    return libraries;
}

RestoreBackupsChange::RestoreBackupsChange(std::vector<UndoableBackup> backups) : m_backups(std::move(backups)) {}

QString RestoreBackupsChange::description() const
{
    return QStringLiteral("Undo the last save (%1 backup(s))").arg(m_backups.size());
}

void RestoreBackupsChange::beforeSave(SaveContext &ctx)
{
    ctx.noteRekordboxBaselineRecordedBySave();
    bool before = false;
    const std::string stickRoot = ctx.stickRoot();
    if (!stickRoot.empty() && infrastructure::local::savedSinceRecordInStep(pathFromUtf8(stickRoot), &before)) {
        before = false;
    }
    ctx.onAfterCommit([&ctx, before](const SaveContext::AfterCommit &) { noteRecordAfterUndo(ctx, before); });
}

ChangeOutcome RestoreBackupsChange::apply(SaveContext &ctx)
{
    QStringList missing;
    for (const UndoableBackup &backup : m_backups) {
        infrastructure::backup::FilesystemBackupStore store(backup.backupDir.toStdString());
        if (!store.isRestorable(backup.id.toStdString())) {
            missing << backup.id;
        }
    }
    if (!missing.isEmpty()) {
        ctx.log().record("undo: refused, " + std::to_string(missing.size()) + " of "
                         + std::to_string(m_backups.size()) + " backup(s) are gone: "
                         + missing.join(QStringLiteral(", ")).toStdString());
        return ChangeOutcome::failure(
            QStringLiteral("Undo Last Save needs %1 of its %2 backup(s), and they are no longer on the stick (%3). "
                           "Nothing was restored.")
                .arg(missing.size())
                .arg(m_backups.size())
                .arg(missing.join(QStringLiteral(", "))));
    }

    // The room for all of them, before the first is put back: after it, what
    // it replaced is kept on the stick as well, and an undo that stops at the
    // second has to be put back itself, on a stick with less room than before
    // (#470). A record whose figure can't be told is left to restore() below.
    std::uint64_t needed = 0;
    std::uint64_t takenByThen = 0;
    std::optional<std::uint64_t> free;
    for (auto it = m_backups.rbegin(); it != m_backups.rend(); ++it) {  // as they are restored
        const std::string dir = it->backupDir.toStdString();
        infrastructure::backup::FilesystemBackupStore store(dir);
        std::uint64_t freedAfter = 0;
        const std::uint64_t forThis = store.restoreSpaceNeeded(it->id.toStdString(), &freedAfter).value_or(0);
        needed = std::max(needed, takenByThen + forThis);
        takenByThen += forThis - freedAfter;
        if (const auto here = infrastructure::backup::freeBytesIfKnown(pathFromUtf8(dir))) {
            free = std::min(free.value_or(*here), *here);
        }
    }
    if (free && *free < needed) {
        ctx.log().record("undo: refused before anything was written: it could need " + std::to_string(needed)
                         + " bytes, the stick has " + std::to_string(*free));
        return ChangeOutcome::failure(
            QStringLiteral("There is not enough space on the stick to undo the last save: it needs %1 MB free, and %2 MB "
                           "is free. Nothing was changed, and the backup is kept. Make room on the stick, then press Undo "
                           "Last Save again.")
                .arg(megabytesText(needed, true), megabytesText(*free, false)));
    }

    // Everything the restores are about to overwrite, so a failure part-way
    // is rolled back rather than left half undone.
    for (const UndoableBackup &backup : m_backups) {
        infrastructure::backup::FilesystemBackupStore store(backup.backupDir.toStdString());
        for (const application::BackupRecord &record : store.list()) {
            if (record.id != backup.id.toStdString()) {
                continue;
            }
            for (const std::string &file : record.filePaths) {
                ctx.protectForThisChange(file);
            }
            // Files the save created, which the restore removes: a
            // rollback has to bring them back too.
            for (const std::string &file : record.absentPaths) {
                ctx.protectForThisChange(file);
            }
        }
    }

    // Until the end says how the record is (logRecordInStep): the stick may
    // be pulled between two files, and the last line there is the undone
    // save's.
    ctx.log().record(infrastructure::local::RecordNotInStepLogLine);
    ctx.log().sync();

    int restored = 0;
    for (auto it = m_backups.rbegin(); it != m_backups.rend(); ++it) {
        infrastructure::backup::FilesystemBackupStore store(it->backupDir.toStdString());
        if (!store.restore(it->id.toStdString())) {
            // The pre-restore copies of the records that did go through
            // stay: the save loop rolls those files back next, and if that
            // fails too the copies are the only record of what was there.
            // The store removes a copy itself only when its restore wrote
            // nothing at all.
            // The store says what went wrong -- a damaged archive and a
            // stick with no room for the files read the same "false" and
            // used to be reported alike, as an unreadable backup (#27).
            return ChangeOutcome::failure(
                QStringLiteral("Undo Last Save stopped at backup %1: %2. Nothing it had restored was kept.")
                    .arg(it->id, QString::fromStdString(store.lastRestoreError())));
        }
        restored++;
    }
    ctx.log().record("undo: restored " + std::to_string(restored) + " backup(s) of the last save");

    // A Clean Up save listed the files of the rows it removed in Delete
    // Orphaned Files, each entry naming the backup that holds those rows.
    // The rows are back now, so those files are not orphaned any more;
    // left listed, the page offered to delete files the library uses again
    // (deleting them was refused, but the list said otherwise).
    const QString &catalogPath = ctx.rekordboxPath().isEmpty() ? ctx.enginePath() : ctx.rekordboxPath();
    if (!catalogPath.isEmpty()) {
        std::set<std::string> ids;
        for (const UndoableBackup &backup : m_backups) {
            ids.insert(backup.id.toStdString());
        }
        const std::string stickRoot = infrastructure::paths::stickRootForCatalogPath(catalogPath.toStdString());
        const std::string pendingPath = pathToUtf8(infrastructure::paths::stickPendingDeletions(stickRoot));
        // Rewritten inside this change, so a rollback of it puts the list
        // back along with the catalogs.
        ctx.protectForThisChange(pendingPath);
        // An undo that cannot drop these lines leaves the stick saying
        // two different things: the rows are back, and the files they
        // name are still listed as waiting to be deleted.
        //
        // Said out loud, not refused. By the time this runs the catalogs
        // are already restored, and failing here would have the save
        // loop roll that restore back out: the undo undone over a
        // bookkeeping file, on exactly the stick that is full or failing
        // and where getting the library back mattered most. Nothing is
        // destroyed by the stale lines either -- Free Up Space
        // re-checks every entry against the catalogs first and leaves a
        // file that a row still names alone.
        if (!infrastructure::cleanup::PendingDeletionManifest(pendingPath).removeForBackups(ids)) {
            ctx.log().record("undo: the list of files waiting to be deleted could not be updated; it still names "
                             "files this undo put back, which a later pass will leave alone");
            ctx.onFinish([](bool ok) {
                if (ok) {
                    // No promise that this tidies itself up: Delete
                    // Orphaned Files keeps every entry it will not act
                    // on, so these lines stay on the page until a later
                    // save rewrites the list. Saying otherwise would
                    // leave someone waiting for it.
                    throw SaveTidyUpFailed(
                        "Your library is back. The stick's list of files waiting to be deleted could not be "
                        "updated, so it still names files the undo restored. Nothing is deleted on that list "
                        "alone, but those tracks stay on the Free Up Space page for now.");
                }
            });
        }
    }
    return ChangeOutcome::success();
}

}  // namespace seabass::gui
