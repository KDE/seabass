// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <functional>
#include <map>
#include <optional>
#include <stdexcept>
#include <set>

#include "infrastructure/scratch_dir_guard.hpp"

#include <cstdint>

#include <QString>
#include <QStringList>

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "application/ports/backup_store.hpp"
#include "infrastructure/backup/stick_space.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/ports/operation_log.hpp"
#include "application/ports/progress_reporter.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/undo_tracking.hpp"

namespace seabass::infrastructure::backup
{
class FilesystemBackupStore;
}

namespace seabass::gui
{

// Thrown by a finish hook when everything the save wrote landed and only
// a tidy-up beside it did not: reported to the user, never as a failed
// save (see FinishOutcome::warning, and OneLibraryLogNotFolded, which
// runFinishHooks() treats the same way). Telling someone a save failed
// when it did not has them do it again, which for a removal means doing
// it twice.
class SaveTidyUpFailed : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

// A size in MB with one decimal, as Seabass writes it elsewhere: rounded up
// for what is needed and down for what is there, so that the two never read
// alike.
QString megabytesText(std::uint64_t bytes, bool roundUp);

// SaveContext::noteBeforeWriting()'s words.
inline constexpr const char *NoteNotWritten =
    "the note Undo Last Save needs for a save that is cut off could not be written to the stick";

// Everything one Save shares across the changes it applies. Lives on the
// worker thread for exactly one save loop; never touched by the GUI.
//
// PRECONDITION: the caller holds the stick's write lock for the whole
// lifetime of this object (LibraryEditSession::save() takes it around the
// save loop). Nothing in here takes that lock itself, and nothing in here
// may: StickWriteLock is flock() on an open file description and does not
// nest, so a second acquisition from inside the save throws StickBusyError
// exactly as a competing session would.
//
// - backupOnce(): the pre-write backup of a file, made at most once per
//   save however many changes touch it. All files backed up under one
//   label go into ONE backup record per save (a cue removed from 200
//   tracks is one entry in Manage Backups, and one restore on undo),
//   which is what the undo list remembers.
// - shared<T>(): per-save, per-key resources -- a format's writer plus
//   its scratch copy (FormatWriteSession), a OneLibrary mirror writer --
//   created by the first change that asks and reused by the rest, so
//   per-item changes keep the batch efficiency the old all-in-one tasks
//   had.
// - onFinish(): hooks run after the loop in creation order, even after a
//   cancel or a failure (a scratch copy commits what completed).
// - beginChange() / endChange() / rollBackChange(): a change lands whole or
//   not at all. Every file it declares, and every file it protects on the
//   way (backupOnce() does, so does a scratch copy), is copied aside before
//   it runs; if it fails, the save's writers are closed and those files are
//   put back, so no catalog keeps half of a change that failed.
// - markSaveFailed() / rollBackSave(): and so does the save. The first copy
//   any change takes of a file is that file as it was before the save, and
//   is kept until the save ends; a save that fails anywhere -- a change, or
//   a scratch copy's commit -- puts every one of them back, and a scratch
//   copy commits nothing. Sebastian, 2026-11-01: a change left half written
//   has no use. Round 11 found a junk-cue save stopped at 202 of 283 that
//   left Engine and OneLibrary rewritten and the analysis files not, which
//   is the three formats of one library disagreeing because of Seabass.
class SaveContext
{
public:
    using StatusSink = std::function<void(const QString &)>;

    SaveContext(application::CancellationToken cancel, application::ProgressReporter &progress, StatusSink status,
                QString rekordboxPath, QString enginePath);
    ~SaveContext();
    SaveContext(const SaveContext &) = delete;
    SaveContext &operator=(const SaveContext &) = delete;

    const application::CancellationToken &cancel() const { return m_cancel; }
    application::ProgressReporter &progress() { return m_progress; }
    // "What is going on right now", shown next to the progress bar.
    void status(const QString &text);

    const QString &rekordboxPath() const { return m_rekordboxPath; }
    const QString &enginePath() const { return m_enginePath; }
    // rekordbox and OneLibrary share the PIONEER root.
    QString pathFor(const QString &format) const;
    std::string stickRoot() const;
    // Rewrites the stick's note of the records this save has made; see
    // infrastructure/backup/interrupted_save.hpp. False, and logged, when
    // the note could not be written.
    bool noteSaveInProgress();
    // The same before anything the records are of is written: throws
    // NoteNotWritten when the note could not be, tried for about a second
    // unless the stick is full. A save cut off without it
    // would leave a stick half written, and Undo Last Save not offered for
    // it once Seabass starts again (#589).
    void noteBeforeWriting();

    application::OperationLog &log();
    application::BackupStore &backupStore();
    // The same store, as itself: the archive-backed record is a
    // FilesystemBackupStore feature, not part of the port.
    infrastructure::backup::FilesystemBackupStore &archiveStore();

    // Deletes automatic backups, oldest first, if this stick has dropped
    // below its headroom -- and only then. Returns the bytes freed.
    //
    // Space is the binding constraint rather than time: a cue backup stays
    // on the stick permanently, nothing prunes it, and both real sticks
    // sampled were 95% and 97% full. While there is room a backup is worth
    // far more than the space it occupies, so this does nothing at all
    // until the stick is genuinely tight.
    //
    // Automatic records only. What the user asked for is the user's. And
    // every record this save made is kept, because together they are what
    // Undo Last Save restores -- a save makes one per kind of change, so
    // keeping only the newest automatic record could cut its own undo in
    // half.
    //
    // Call only after a save that SUCCEEDED. After a failure or a cancel
    // the backups are precisely the thing that saves you.
    std::uint64_t releaseAutomaticBackupsIfTight();
    // The same decision against a StickSpace handed in rather than
    // measured, so a test can put the stick under its headroom without a
    // genuinely full disk. Split out because the version that measures
    // could only ever be tested by filling a real volume, and so was
    // never tested at all -- it spent its whole life throwing
    // StickBusyError on a lock its own caller held and returning 0.
    std::uint64_t releaseAutomaticBackupsIfTight(const infrastructure::backup::StickSpace &space);
    // Test seam: the version that measures reads `space` instead. A test
    // whose saves must keep their records (save_backup_discard_under_lock_test's
    // setup) would otherwise see them released whenever the disk its
    // scratch stick lives on is nearly full, as a developer's often is.
    void setMeasuredSpaceForTesting(const infrastructure::backup::StickSpace &space) { m_spaceForTesting = space; }

    // Backs `file` up under `label` unless this save already did; records
    // the backup for undo. Returns true when a backup was made now.
    bool backupOnce(const std::string &file, const std::string &label);
    // Backs every target up in one pass, grouped by label, before the save
    // applies anything. One archive per label rather than one append per
    // file, so a 201-cue save pays one durable write instead of 201 -- and
    // the whole backup is on the stick before the first live file is
    // touched, which the per-item path could not promise.
    // `countFiles`: tick progress() once per file, from 0, as the first
    // stretch of the save's one bar (#58); the save loop announces the
    // bar, with countBackupFiles() in its total, before calling this. A
    // backup made in the middle of the item loop must not tick at all,
    // or the items' own count would move under it.
    void backupAllNow(const std::vector<BackupTarget> &targets, bool countFiles = false);
    // How many files backupAllNow(targets) would copy: the targets and
    // their WAL sidecars, each file once, less what this save already
    // backed up. The same rule backupAllNow() applies, so the progress
    // total announced from this is the count it ticks to.
    size_t countBackupFiles(const std::vector<BackupTarget> &targets) const;
    // Throws away the records this save took, for the one case where
    // they are certainly not wanted: the save failed and rollBackSave()
    // put everything back, so they are backups of a stick that never
    // changed. Round 5 found one on a stick too full for the save to
    // proceed -- a complete record, backup.zip and manifest, taking
    // space that the save had just refused for want of. NOT called after
    // a save that landed or was cancelled (its backup is the way back
    // from what landed) or when the rollback left anything behind (then
    // it is the only way back).
    void discardBackupsTakenThisSave();
    // Whether the stick has the room to finish a save that may write
    // `mayWrite` and to put all of it back should a write fail (#470): set,
    // with both numbers, when it has not. The databases are written in
    // place, and what goes back is written whole beside what is there, so a
    // stick that filled up during a save could hold half of it for good.
    // Needed are:
    // - the largest file once, for its copy while it is put back;
    // - the largest database once more, for what the save adds before that:
    //   a write-ahead log, a scratch copy put in place. For OneLibrary at
    //   least 4.2 MB, however small it is, as its log gets that long;
    // - the clusters the files grow by for good (ClusterGrowth), and `images`;
    // - 1 MB for the log, the note of the save and its folders;
    // - the backups still to come, at the files' own size.
    // Not set when the stick can't be measured, where a write that fails says
    // so, nor when no database is among them: any other file is replaced as
    // it is put back, and such a save is how a full stick gets room.
    struct ShortOfRoom
    {
        std::uint64_t needed = 0;
        std::uint64_t free = 0;
    };
    std::optional<ShortOfRoom> shortOfRoom(const std::vector<BackupTarget> &mayWrite,
                                           const std::vector<ImageAdded> &images = {}) const;
    // From here on a file of the stick that `mayWrite` does not name is backed
    // up on the way only while there is room left to put everything back:
    // backupOnce() throws before it copies one there is no room for, and the
    // save goes back whole. For the same saves as shortOfRoom().
    void keepRoomToPutBack(const std::vector<BackupTarget> &mayWrite);
    // The id of the backup this save made for `file` (empty if none yet),
    // for records that want to name it (the pending-deletion manifest).
    std::string backupIdOf(const std::string &file) const;

    template <class T>
    T &shared(const std::string &key, const std::function<std::unique_ptr<T>()> &make)
    {
        auto it = m_shared.find(key);
        if (it == m_shared.end()) {
            std::shared_ptr<T> made(make());
            it = m_shared.emplace(key, std::shared_ptr<void>(made)).first;
        }
        return *static_cast<T *>(it->second.get());
    }

    // The shared() resource for this key if it is still here, nullptr if
    // it never existed or a rolled-back change closed it. For a finish
    // hook, which runs after rollBackChange() may have cleared them all
    // and must not hold a reference across that.
    template <typename T>
    T *sharedIfPresent(const std::string &key)
    {
        auto it = m_shared.find(key);
        return it == m_shared.end() ? nullptr : static_cast<T *>(it->second.get());
    }

    // shared(), for a resource that has to outlive a rolled-back change: a
    // FormatWriteSession, whose commit still has to carry the changes that
    // landed before the one that failed. rollBackChange() closes every
    // shared() resource and none of these.
    template <class T>
    T &sharedForWholeSave(const std::string &key, const std::function<std::unique_ptr<T>()> &make)
    {
        auto it = m_wholeSaveShared.find(key);
        if (it == m_wholeSaveShared.end()) {
            std::shared_ptr<T> made(make());
            it = m_wholeSaveShared.emplace(key, std::shared_ptr<void>(made)).first;
        }
        return *static_cast<T *>(it->second.get());
    }

    // The sharedForWholeSave() resource for this key if a change created
    // one, nullptr if none did.
    template <class T>
    T *sharedForWholeSaveIfPresent(const std::string &key)
    {
        auto it = m_wholeSaveShared.find(key);
        return it == m_wholeSaveShared.end() ? nullptr : static_cast<T *>(it->second.get());
    }

    // One change at a time, driven by runSaveLoop(). beginChange() copies
    // the declared files aside; protectForThisChange() does the same for a
    // file the change is about to write that it did not declare, once per
    // change, and does nothing outside one. Throws when a file cannot be
    // copied, which fails the change before it has written anything.
    void beginChange(const std::vector<BackupTarget> &declared);
    void protectForThisChange(const std::string &file);
    // Writes to `liveFile` land in `writtenFile` for the rest of this save
    // (a scratch copy), so that is the file a failed change must put back.
    void redirectWrites(const std::string &liveFile, const std::string &writtenFile);
    // Where a write to `liveFile` has to go: `liveFile` itself, or the
    // scratch copy a redirect points at. A change that opens a file by
    // path of its own -- rather than through a writer this class hands out
    // -- has to ask, or it writes the live file behind the redirect and
    // the scratch lands on top of its work at the end of the save.
    std::string writeTargetFor(const std::string &liveFile) const;
    void endChange();
    // Closes every shared() writer, then puts back every file this change
    // protected. Returns the first file that could not be put back.
    std::optional<QString> rollBackChange();
    // hook(true) once a change has landed, hook(false) once it was rolled
    // back.
    void onChangeEnd(std::function<void(bool landed)> hook);

    // This save is going back whole: from here no scratch copy commits
    // (FormatWriteSession asks), and the save loop calls rollBackSave()
    // once the finish hooks have closed what they hold. Set by the save
    // loop when a change failed, or when a finish hook's commit did.
    void markSaveFailed() { m_saveFailed = true; }
    bool saveFailed() const { return m_saveFailed; }
    // Closes every writer, then puts every file this save wrote back as it
    // was before the save: the copy the first change to protect it took. A
    // scratch copy is not among them; it never reached the stick, or, when
    // its commit landed before another failed, the live file it replaced
    // is (the copy beginChange() took before the redirect, kept for this).
    // No write-ahead log is folded afterwards: a database and its sidecars
    // go back together, as they were. Returns the first file that could not
    // be put back; the save's backup records are then the way back.
    std::optional<QString> rollBackSave();
    // After a rollBackSave() that failed: what holds files it could not put
    // back, by the names the libraries have on screen ("DeviceLibrary and
    // Engine"). Empty when all went back.
    QString notPutBack() const { return m_notPutBack; }
    // Whether this save has made a backup to undo it from.
    bool hasBackup() const { return !m_backups.empty(); }

    // A database this save wrote through a connection that keeps a
    // write-ahead log, and how to fold it. Registered by whoever opens the
    // writer, so a rolled-back save can fold what its restore brought back
    // without this class knowing any format's filenames -- and so the fold
    // follows the WRITER's database rather than whatever the change that
    // happened to fail had protected.
    // `wrote` is asked before the writers are destroyed on a rollback, so
    // the fold never opens a database the save only looked at.
    void noteWalDatabase(const std::string &dbPath,
                         std::function<std::optional<std::uint64_t>(const std::string &)> fold,
                         std::function<bool()> wrote);

    // What the save did, as a hook after the commit sees it.
    struct AfterCommit
    {
        // The changes on the stick now, as SaveLoopResult::appliedIds has
        // them after the commit: in order, skips included; empty when the
        // commit itself failed and nothing it covered landed.
        QStringList appliedIds;
        QStringList skippedIds;
        // No change failed, the save was not cancelled, and the commit
        // landed.
        bool succeeded = false;
        // PendingChange::rekordboxWrites() of every applied change that
        // was not skipped, in the order they were applied.
        std::vector<RekordboxWrite> rekordboxWrites;
    };
    // A hook run once at the very end of runSaveLoop(), after the finish
    // hooks have committed and the player's import record is settled, on
    // the save's own thread: for a record of what the save did, which has
    // to read the stick as the save left it (the rekordbox baseline). Runs
    // after a stopped or failed save too; the hook decides from
    // AfterCommit. A hook that throws does not stop the rest, and its
    // message is a warning on the save, not a failure: by then every change
    // it reports on has landed, and calling the save failed would have the
    // user apply them a second time.
    void onAfterCommit(std::function<void(const AfterCommit &)> hook);
    // Runs every after-commit hook once, in the order registered; the
    // messages of those that threw, in that order.
    std::vector<QString> runAfterCommitHooks(const AfterCommit &after);
    // A change of this save settles the rekordbox baseline itself: it
    // records it, the origin ledger included (RecordRekordboxBaselineChange),
    // or puts it back from a backup (RestoreBackupsChange). The save loop's
    // own ledger step leaves the file alone.
    void noteRekordboxBaselineRecordedBySave() { m_baselineRecordedBySave = true; }
    bool rekordboxBaselineRecordedBySave() const { return m_baselineRecordedBySave; }
    // Whether the record has every change Seabass made, as this save left
    // it (RekordboxBaseline::authorUnknown); no unless said.
    void noteRecordInStep(bool inStep) { m_recordInStep = inStep; }
    bool recordInStep() const { return m_recordInStep; }

    void onFinish(std::function<void(bool ok)> hook);
    // Runs every hook once, creation order; a throwing hook does not stop
    // the rest.
    struct FinishOutcome
    {
        // A hook failed and what it was committing did not land: the caller
        // must report every change as still pending.
        std::optional<QString> error;
        // The changes DID land and only a tidy-up failed (a write-ahead log
        // that would not fold): worth telling the user, never worth making
        // them save again, which would apply the same removals twice.
        std::optional<QString> warning;
    };
    FinishOutcome runFinishHooks(bool ok);

    // Why a change skipped what it was staged for, as a whole sentence: the
    // summary shows it once the save has gone through.
    void warnAfterSave(const QString &sentence)
    {
        if (!m_warningsAfterSave.contains(sentence)) {
            m_warningsAfterSave.push_back(sentence);
        }
    }
    const QStringList &warningsAfterSave() const { return m_warningsAfterSave; }

    std::vector<UndoableBackup> takeBackups();

private:
    std::optional<infrastructure::backup::StickSpace> m_spaceForTesting;

    // The -wal / -journal beside a SQLite database, when they exist and
    // hold bytes: backed up with the main file so a restore cannot go
    // back to an older state than the stick actually had.
    static std::vector<std::string> walSidecarsOf(const std::string &file);
    // What backupAllNow() copies, see planBackup() in the .cpp.
    struct BackupPlan
    {
        std::vector<std::string> labelOrder;
        std::map<std::string, std::vector<std::string>> byLabel;
        // Declared removeOnRestoreIfAbsent and not there: noted in the
        // label's record as absent, not copied, and not counted.
        std::map<std::string, std::vector<std::string>> absentByLabel;
        size_t files() const;
    };
    BackupPlan planBackup(const std::vector<BackupTarget> &targets) const;

    application::CancellationToken m_cancel;
    application::ProgressReporter &m_progress;
    StatusSink m_status;
    QString m_rekordboxPath;
    QString m_enginePath;
    std::unique_ptr<application::OperationLog> m_log;
    std::unique_ptr<infrastructure::backup::FilesystemBackupStore> m_backupStore;
    std::map<std::string, std::string> m_backedUp;  // normalizedPathKey(file) -> backup id
    std::map<std::string, std::string> m_recordByLabel;  // label -> this save's record for it
    std::vector<UndoableBackup> m_backups;
    // The records an earlier save that never finished had noted on the stick
    // when this one first wrote there.
    std::optional<std::vector<std::string>> m_earlierNote;
    bool m_noteMissing = false;  // the stick does not name every record of this save
    // Declared before m_shared so it is destroyed after it: writers close
    // before the sessions whose scratch copies they may hold open.
    std::map<std::string, std::shared_ptr<void>> m_wholeSaveShared;
    std::map<std::string, std::shared_ptr<void>> m_shared;
    struct WalDatabase
    {
        std::string path;
        std::function<std::optional<std::uint64_t>(const std::string &)> fold;
        std::function<bool()> wrote;
    };
    std::map<std::string, WalDatabase> m_walDatabases;  // normalizedPathKey -> how to fold it
    std::vector<std::function<void(bool)>> m_finishHooks;
    QStringList m_warningsAfterSave;
    bool m_hooksRan = false;
    std::vector<std::function<void(const AfterCommit &)>> m_afterCommitHooks;
    bool m_afterCommitRan = false;
    bool m_baselineRecordedBySave = false;
    bool m_recordInStep = false;
    // The save's first "backed up" line is on the stick before the save
    // writes there: pulled halfway, the stick would else keep what was
    // written and an "in step" line from before it as the log's last (#457).
    void syncBackupLine();
    bool m_backupLineSynced = false;

    // Whether this save has a stick to log to; tests run without one.
    bool hasStick() const { return !m_rekordboxPath.isEmpty() || !m_enginePath.isEmpty(); }

    struct Checkpoint
    {
        std::string original;
        std::string copy;  // empty when the file did not exist
        // The copy is the file as it was before the save, and the save's
        // own (m_saveCheckpoints holds it too, in m_saveCheckpointDir): a
        // change that drops this checkpoint must not delete the copy.
        bool keptForSave = false;
    };
    // Which libraries the files in `keys` (normalizedPathKey) are of, by the
    // names they have on screen.
    static QString librariesOf(const std::vector<Checkpoint> &checkpoints, const std::set<std::string> &keys);
    // Puts every checkpoint in `checkpoints` back, newest first: copies
    // over, files that did not exist removed. Fills `notPutBack` with the
    // ones that did not go back and counts in `putBack` the ones that did;
    // returns the first error.
    std::optional<QString> putBack(const std::vector<Checkpoint> &checkpoints, std::set<std::string> &notPutBack,
                                   int &putBack);
    // A database with only part of its set put back has one generation's
    // .db beside another's sidecars, which SQLite would replay into it on
    // the next open: its sidecars are renamed out of reach. True when it
    // was one of those.
    bool setAsideMixedSidecars(const std::string &dbPath, const std::set<std::string> &notPutBack);
    // A scratch copy (a redirectWrites() target) or one of its sidecars.
    bool isScratchCopy(const std::string &file) const;
    bool m_saveFailed = false;
    QString m_notPutBack;
    // The .seabass-stale files setAsideMixedSidecars() made in this save,
    // removed again once rollBackSave() has put everything back.
    std::vector<std::string> m_setAsideThisSave;
    std::optional<infrastructure::ScratchDirGuard> m_saveCheckpointDir;
    std::vector<Checkpoint> m_saveCheckpoints;
    std::set<std::string> m_saveProtected;  // normalizedPathKey, this save
    bool m_inChange = false;
    void lookAtLateBackup(const std::string &file);
    std::set<std::string> m_counted;  // normalizedPathKey, keepRoomToPutBack()'s files
    std::uint64_t m_roomKept = 0;     // 0: not held to it
    std::optional<infrastructure::ScratchDirGuard> m_checkpointDir;
    std::vector<Checkpoint> m_checkpoints;
    // Names the checkpoint copies, and NEVER goes down. m_checkpoints
    // used to name them by its own size(), and redirectWrites() erases
    // from that vector -- so the next protect reused a name still in use
    // and copy_file(overwrite_existing) wrote over another checkpoint's
    // saved bytes. A rollback then restored one file's contents onto a
    // different file and reported success.
    std::size_t m_nextCheckpointName = 0;
    std::set<std::string> m_protected;               // normalizedPathKey, this change
    std::map<std::string, std::string> m_redirects;  // normalizedPathKey(live) -> written
    std::vector<std::function<void(bool)>> m_changeEndHooks;
};

}  // namespace seabass::gui
