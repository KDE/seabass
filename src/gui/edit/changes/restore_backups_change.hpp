// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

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
class RestoreBackupsChange : public PendingChange
{
public:
    explicit RestoreBackupsChange(std::vector<UndoableBackup> backups);
    // Part of the words apply() refuses with when a record it needs is gone
    // or not the one its save made: Carry On's put-back knows that refusal
    // by them (LibraryEditSession::onSaveFinished()).
    static QString recordsGoneWords();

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

    std::vector<UndoableBackup> m_backups;
};

}  // namespace seabass::gui
