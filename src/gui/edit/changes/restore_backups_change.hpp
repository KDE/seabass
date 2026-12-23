// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <functional>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "gui/edit/pending_change.hpp"
#include "gui/undo_tracking.hpp"
#include "infrastructure/database_read_copy.hpp"

namespace seabass::gui
{

// Every file this save's records name (SaveContext::recordFiles()),
// fingerprinted as it is now (#413), by application::normalizedPathKey:
// from what the save wrote where it can, read back where it must. Called
// at the end of a finished save, under its lock. A file that cannot be
// fingerprinted gets undoFingerprintUnknown().
UndoFingerprints afterFingerprintsOf(const std::vector<std::string> &files, SaveContext &ctx);
// Every file the records of `backups` name, read from the records.
std::vector<std::string> recordFilesOf(const std::vector<UndoableBackup> &backups);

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
    // Carry On's put-back: the end of the save asks the times of what it
    // wrote, for the first half's fingerprints (SaveContext::keepWrittenTimes()).
    void keepWrittenTimes() { m_keepWrittenTimes = true; }
    // `after`: what the files looked like when the save ended
    // (afterFingerprintsOf()). Before writing anything, under the undo's
    // lock, every file the records would restore, remove or move back is
    // compared with what is on the stick now: one that differs refuses the
    // undo, as a player or another program wrote it since (#413); one
    // without a fingerprint refuses as "cannot tell". Without `after` (the
    // undo of a save that did not finish) only compareWithCutOffStamps()
    // is compared, if given.
    // `stickName`, for the refusal: "USB Stick X", or empty.
    explicit RestoreBackupsChange(std::vector<UndoableBackup> backups, std::optional<UndoFingerprints> after = std::nullopt,
                                  QString stickName = {});
    // For the undo of a save this session saw cut off, which has no
    // fingerprints: Carry On's stamps of its files, as the save last saw
    // them. A file that reads otherwise now is refused (#413).
    void compareWithCutOffStamps(std::vector<std::pair<std::string, infrastructure::StickDatabaseStamp::File>> stamps)
    {
        m_cutOffStamps = std::move(stamps);
    }
    // The undo after a run cut off by a pull (#413): a save that did not
    // finish, or this undo itself, stopped halfway. A file may then be in
    // any state that is Seabass's own: as `after` says (the last finished
    // save, or the first half), anything the cut-off runs began to write
    // to it (`writes`), as one of the backups holds it, absent where the
    // records say it was absent before the save, moved by a run. A
    // database written in place, which has no write noted, may also match
    // Carry On's stamp of it. A file in none of them refuses (the offer
    // stays: the stick holds part of a save or of an undo). One the run was
    // writing as it stopped, or whose state the save could not see
    // (`unknown`), asks first: allowOver() names those the person said yes
    // to. `undoCutOff`: the run cut off was this undo, not the save.
    void compareAfterCutOff(CutOffWrites writes, std::vector<std::string> unknown, bool undoCutOff)
    {
        m_cutOffMode = true;
        m_writes = std::move(writes);
        m_unknown = std::move(unknown);
        m_undoCutOff = undoCutOff;
    }
    void allowOver(std::set<std::string> keys) { m_allowedOver = std::move(keys); }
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
    // The same after a cut-off run (compareAfterCutOff()).
    std::optional<ChangeOutcome> refusalAfterCutOff(SaveContext &ctx) const;
    // The stick, or its backups folder, gone: a pull, whatever the files read as.
    std::optional<ChangeOutcome> refusalForAPull(SaveContext &ctx, const std::string &stickRoot) const;
    bool m_keepWrittenTimes = false;
    std::vector<std::pair<std::string, infrastructure::StickDatabaseStamp::File>> m_cutOffStamps;
    bool m_cutOffMode = false;
    CutOffWrites m_writes;
    std::vector<std::string> m_unknown;
    bool m_undoCutOff = false;
    std::set<std::string> m_allowedOver;

    std::vector<UndoableBackup> m_backups;
    std::optional<UndoFingerprints> m_after;
    QString m_stickName;
};

}  // namespace seabass::gui
