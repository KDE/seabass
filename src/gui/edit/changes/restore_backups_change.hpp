// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <functional>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "gui/edit/pending_change.hpp"
#include "gui/undo_tracking.hpp"

namespace seabass::gui
{

// The undo of one save ("Undo Last Save"): puts every file that save backed
// up back the way it was, newest backup first.
//
// All or nothing. A save makes one backup record per kind of change, and
// each is only half the undo on its own. If any record is gone -- deleted
// by `seabass-cli --clean`, or released for space -- nothing is restored
// and the error names the missing ones. This used to skip a missing record,
// restore the rest and report the undo as done, leaving the stick half in
// one state and half in the other while the page said all was well. And if
// a restore fails part-way, what was already restored is put back by the
// save's rollback, since every file about to be overwritten is protected
// first.
// Every file the records of `backups` name (backed up, created by the
// save, moved by it), fingerprinted as it is now (#413). Called at the
// end of a finished save, under its lock.
UndoFingerprints afterFingerprintsOf(const std::vector<UndoableBackup> &backups);
// The files themselves, without looking at them.
std::vector<std::string> recordFilesOf(const std::vector<UndoableBackup> &backups);

class RestoreBackupsChange : public PendingChange
{
public:
    // `after`: what the files looked like when the save ended
    // (afterFingerprintsOf()). Before writing anything, under the undo's
    // lock, each is compared with what is on the stick now: one that
    // differs refuses the undo, as a player or another program wrote it
    // since (#413). Files without one are not checked. `stickName`, for
    // the refusal: "USB Stick X", or empty.
    explicit RestoreBackupsChange(std::vector<UndoableBackup> backups, UndoFingerprints after = {},
                                  QString stickName = {});
    // Test seam, process-wide: runs as apply() starts, before the records
    // are looked at (a pull just then).
    static void setBeforeRecordsCheckForTesting(std::function<void()> hook);

    QString id() const override { return QStringLiteral("undo:last-save"); }
    QString description() const override;
    QString unit() const override { return QStringLiteral("undo steps"); }
    QStringList formatsTouched() const override { return {"rekordbox", "engine", "onelibrary"}; }
    // Each backup sits in its stick's Seabass/backups folder, under the root.
    QStringList targetPaths() const override
    {
        QStringList paths;
        for (const UndoableBackup &backup : m_backups) {
            paths << backup.backupDir;
        }
        return paths;
    }

    std::vector<std::string> otherFilesReplaced() const override;
    // An Undo puts the stick's rekordbox baseline back with export.pdb,
    // from the same backup: the save loop's ledger step must not move the
    // record on after it (#404).
    void beforeSave(SaveContext &ctx) override;
    ChangeOutcome apply(SaveContext &ctx) override;

private:
    // The lists Free Up Space backs up (freeUpSpaceBackupSet()) name what
    // its save removed for good. Put back as they were, they would name
    // files and kept analyses that are gone: an entry of the list of
    // files waiting to be deleted whose file is gone, and a kept
    // analysis's record whose analysis is gone, are left out on the way
    // back in, and the summary says how many. Every other file restores
    // exactly as backed up.
    static void leaveOutWhatIsGone(SaveContext &ctx, const std::set<std::string> &restoredFiles,
                                   const std::string &pendingPath, const std::string &stickRoot);

    // Refuses (and says why) when a file differs from `m_after`; nullopt
    // when the undo may go on.
    std::optional<ChangeOutcome> refusalOverNewerWork(SaveContext &ctx) const;

    std::vector<UndoableBackup> m_backups;
    UndoFingerprints m_after;
    QString m_stickName;
};

}  // namespace seabass::gui
