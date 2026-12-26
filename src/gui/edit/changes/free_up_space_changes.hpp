// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <cstdint>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

#include "gui/edit/pending_change.hpp"
#include "infrastructure/cleanup/pending_deletion_manifest.hpp"
#include "infrastructure/local/kept_rekordbox_analysis_file.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/seabass_paths.hpp"

namespace seabass::gui
{

// Free Up Space's saves (#388). The page stages what is ticked, as every
// other saving page does, and its Save writes it: the orphaned audio files
// deleted, the backups of earlier saves deleted, the kept original
// analyses removed. One change for each of the three, restaged with the
// whole list whenever a tick changes, so the Save button's list reads
// "Delete 12 files", not twelve lines.
//
// What these remove cannot come back through Undo Last Save, which the
// page's confirmation says before Save writes, and the summary says again
// after. The backup before the save holds the lists Seabass keeps
// (freeUpSpaceBackupSet()), not the files themselves.
//
// Every one of them is counted honestly: a file left alone (in use again,
// not on this stick, could not be deleted, not reached after a cancel) is
// counted skipped with a note saying why, never as done. And none of them
// fails a save: a failed save puts back what it backed up, and the lists
// put back while the files stay deleted would be the one thing worse than
// a note.
//
// A stick with no room even for that small backup is saved without it
// (savesWithoutUndoCopy(), #471): this is how a full stick gets room. A
// file only goes once every library on the stick was read again and none
// names it, and the list is written after the files are gone. Stopped in
// between, by a pull or a crash, it still names files that are gone, and
// the next pass takes those entries out.

inline const QString FreeUpSpaceOwner = QStringLiteral("free-up-space");

// What a Free Up Space save backs up before it writes, in one place: the
// list of files waiting to be deleted (always, noted absent where there is
// none, so Undo takes away one a later step made) and the records of the
// kept analyses it removes (`keptRecords`, the "index" of what is kept:
// each record names its track and the grids Seabass wrote). Never the
// audio files, the old backups or the kept analyses themselves: copying
// them into the stick's backups folder would take the space the save is
// meant to free.
//
// So Undo Last Save puts back lists that would name what is gone for good.
// The undo, which is the write, leaves those out on the way back in
// (RestoreBackupsChange): an entry of the list whose file is gone, and a
// record whose kept analysis is gone, and says how many.
std::vector<BackupTarget> freeUpSpaceBackupSet(const std::string &stickRoot,
                                               const std::vector<std::string> &keptRecords);

// The backup records Undo Last Save could still use, of a stick's backups
// folder: `keep` (the session's, from the GUI thread) and the ones an
// interrupted save's note names.
std::set<std::string> undoableBackupIds(const std::string &backupDir, std::set<std::string> keep);

// Whether the track a kept analysis was kept for is on the stick under
// that name (`kind` "engine" for the player's analysis, any other for
// rekordbox's). CannotTell when the track cannot be looked at or the kept
// file cannot be read: such an analysis is never removed. `why` then says
// which file, and why. `folders`: one for all that are asked about in a row,
// or each lists the stick's folders again.
infrastructure::Presence keptAnalysisTrack(const QString &kind, const infrastructure::local::KeptAnalysisFileInfo &info,
                                           const std::filesystem::path &stickRoot,
                                           const std::filesystem::path &engineLibrary,
                                           infrastructure::paths::FolderNames &folders, std::string *why);

// The orphaned audio files ticked on the page, deleted for good. At Save,
// every catalog on the stick is read again and only a file none of them
// references is deleted (resolvePendingDeletions()); one in use again, or
// not on this stick, is left alone, on the disk and in the list. Cancel is
// asked between two files. The list of files waiting to be deleted loses
// exactly the files that went.
class DeletePendingFilesChange : public PendingChange
{
public:
    // libraryPath: a catalog folder of the stick (the page's), which the
    // stick's catalogs are found by.
    // librariesSeen: the formats that were on the stick when the page loaded
    // the list; one of them gone at Save stops the deletion.
    DeletePendingFilesChange(QString libraryPath, std::vector<infrastructure::cleanup::PendingDeletion> files,
                             std::vector<std::string> librariesSeen = {});

    static QString changeId() { return FreeUpSpaceOwner + QStringLiteral(":files"); }
    QString id() const override { return changeId(); }
    QString description() const override;
    QString unit() const override { return QStringLiteral("items"); }
    QString verb() const override { return QStringLiteral("removed"); }
    int unitsWritten() const override { return static_cast<int>(m_files.size()); }
    int unitsSkipped() const override { return m_skipped; }
    bool writesRows() const override { return false; }
    QStringList formatsTouched() const override { return {}; }
    QStringList targetPaths() const override { return {m_libraryPath}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    bool savesWithoutUndoCopy() const override { return true; }
    ChangeOutcome apply(SaveContext &ctx) override;

    const std::vector<infrastructure::cleanup::PendingDeletion> &files() const { return m_files; }
    std::uint64_t bytes() const;

private:
    QString m_libraryPath;
    std::vector<infrastructure::cleanup::PendingDeletion> m_files;
    std::vector<std::string> m_librariesSeen;
    int m_skipped = 0;
};

// The automatic backups of earlier saves ticked on the page, deleted.
// What Undo Last Save could use is worked out again at Save: the
// session's last save as it is when Save is pressed
// (SaveContext::backupsUndoMayNeed()), an interrupted save's note and this
// save's own records; a record that is no longer stale then is left
// alone. Cancel is asked between two records.
class PruneStaleBackupsChange : public PendingChange
{
public:
    // ids: oldest first. keep: the records the library's session would
    // restore (EditSessionRegistry::lastSaveBackupIds) when staged, kept
    // too: what Save reads then only adds to it.
    PruneStaleBackupsChange(QString libraryPath, std::vector<std::string> ids, std::uint64_t bytes,
                            std::set<std::string> keep);

    static QString changeId() { return FreeUpSpaceOwner + QStringLiteral(":backups"); }
    QString id() const override { return changeId(); }
    QString description() const override;
    QString unit() const override { return QStringLiteral("items"); }
    QString verb() const override { return QStringLiteral("removed"); }
    int unitsWritten() const override { return static_cast<int>(m_ids.size()); }
    int unitsSkipped() const override { return m_skipped; }
    bool writesRows() const override { return false; }
    QStringList formatsTouched() const override { return {}; }
    QStringList targetPaths() const override { return {m_libraryPath}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    bool savesWithoutUndoCopy() const override { return true; }
    ChangeOutcome apply(SaveContext &ctx) override;

    const std::vector<std::string> &ids() const { return m_ids; }
    std::uint64_t bytes() const { return m_bytes; }

private:
    QString m_libraryPath;
    std::vector<std::string> m_ids;
    std::uint64_t m_bytes = 0;
    std::set<std::string> m_keep;
    int m_skipped = 0;
};

// One kept analysis to remove: its group's kind ("rekordbox", "earlier" or
// "engine") and whether its track was gone when the page listed it.
struct KeptAnalysisToRemove
{
    QString kind;
    bool gone = false;
    infrastructure::local::KeptAnalysisFileInfo info;
};

// The kept original analyses of the ticked groups, removed for good: each
// entry first, then its record. One whose track was gone when the page
// listed it and is back is left alone (it is one to restore from now).
// Cancel is asked between two entries.
class RemoveKeptAnalysisChange : public PendingChange
{
public:
    // enginePath: the stick's Engine Library folder, empty for the default
    // place; the player's kept analyses name their tracks from it.
    RemoveKeptAnalysisChange(QString libraryPath, QString enginePath, std::vector<KeptAnalysisToRemove> entries);

    static QString changeId() { return FreeUpSpaceOwner + QStringLiteral(":kept"); }
    QString id() const override { return changeId(); }
    QString description() const override;
    QString unit() const override { return QStringLiteral("items"); }
    QString verb() const override { return QStringLiteral("removed"); }
    int unitsWritten() const override { return static_cast<int>(m_entries.size()); }
    int unitsSkipped() const override { return m_skipped; }
    bool writesRows() const override { return false; }
    QStringList formatsTouched() const override { return {}; }
    QStringList targetPaths() const override { return {m_libraryPath}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    bool savesWithoutUndoCopy() const override { return true; }
    ChangeOutcome apply(SaveContext &ctx) override;

    const std::vector<KeptAnalysisToRemove> &entries() const { return m_entries; }
    std::uint64_t bytes() const;

private:
    QString m_libraryPath;
    QString m_enginePath;
    std::vector<KeptAnalysisToRemove> m_entries;
    int m_skipped = 0;
};

// What cannot be undone in a Free Up Space save of these (any may be
// null), in the words the page's confirmation and the save's summary both
// use: "3 files, 1.2 GB, removed for good." and the like, one sentence
// each, in this order. Empty when nothing is staged.
QStringList freeUpSpaceCannotBeUndone(const DeletePendingFilesChange *files, const PruneStaleBackupsChange *backups,
                                      const RemoveKeptAnalysisChange *kept);
// The same for counts and byte totals, for the page: the confirmation
// reads what is ticked, before any change exists to ask.
QStringList freeUpSpaceCannotBeUndone(int files, std::uint64_t fileBytes, int backups, std::uint64_t backupBytes,
                                      int kept, std::uint64_t keptBytes);

// Bytes as the page shows them ("1.2 GB").
QString freeUpSpaceSize(std::uint64_t bytes);

}  // namespace seabass::gui
