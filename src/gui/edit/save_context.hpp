// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <functional>
#include <map>
#include <optional>
#include <stdexcept>
#include <set>

#include "application/path_key.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/scratch_dir_guard.hpp"

#include <chrono>
#include <cstdint>

#include <QString>
#include <QStringList>

#include <functional>
#include <future>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "application/ports/backup_store.hpp"
#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/content_stamp.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/ports/operation_log.hpp"
#include "application/ports/progress_reporter.hpp"
#include "domain/stick_write_speed.hpp"
#include "gui/edit/pending_change.hpp"
#include "infrastructure/local/recorded_my_tags.hpp"
#include "infrastructure/local/rekordbox_baseline_more_file.hpp"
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

// SaveContext::noteBeforeWriting()'s words, a full stick's with
// NoteNotWrittenFull behind them.
inline constexpr const char *NoteNotWritten =
    "the note Undo Last Save needs for a save that is cut off could not be written to the stick";
inline constexpr const char *NoteNotWrittenFull = ": the stick is full";

// The stick did not take a file this save flushed (#542): its name and its
// content are in this computer's memory, and may never be on the stick. The
// save stops and goes back, rather than write a library over it.
class StickDidNotTakeIt : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
    // Said by a restore too (#532), in the same words.
    static constexpr const char *NotTaken = infrastructure::StickDidNotTakeEverything;
};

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

// What the files on the stick a save touched looked like when it last
// knew them (#232 S5): a save cut off by a pulled stick is only carried on
// over a stick nothing else wrote since. `known` pairs a file with its
// stamp (absent is a stamp too); `unknown` are files whose state the save
// could not see at the end, such as a database whose commit the pull cut
// off, or one another program held unreadable.
struct CarryOnStamps
{
    std::vector<std::pair<std::string, infrastructure::StickDatabaseStamp::File>> known;
    std::vector<std::string> unknown;
};

class SaveContext
{
public:
    using StatusSink = std::function<void(const QString &)>;

    SaveContext(application::CancellationToken cancel, application::ProgressReporter &progress, StatusSink status,
                QString rekordboxPath, QString enginePath);
    ~SaveContext();
    SaveContext(const SaveContext &) = delete;
    SaveContext &operator=(const SaveContext &) = delete;

    // From this size on, the undo copy's label names the file it is
    // copying and how many of its MB are done (backupAllNow()).
    static constexpr std::uint64_t UndoCopyLargeFileBytes = 4u << 20;
    // The files the undo copy notes before its first copy, per unit of the
    // bar (BackupPlan::checkUnits()): a note is a look at the file's size
    // and time, far less than a copy.
    static constexpr std::uint64_t UndoCopyFilesCheckedPerUnit = 64;

    const application::CancellationToken &cancel() const { return m_cancel; }
    application::ProgressReporter &progress() { return m_progress; }
    // "What is going on right now", shown next to the progress bar.
    void status(const QString &text) const;

    const QString &rekordboxPath() const { return m_rekordboxPath; }
    const QString &enginePath() const { return m_enginePath; }
    // rekordbox and OneLibrary share the PIONEER root.
    QString pathFor(const QString &format) const;
    std::string stickRoot() const;
    // Rewrites the stick's note of the records this save has made; see
    // infrastructure/backup/interrupted_save.hpp. False, and logged, when
    // there are records to name and the note could not be written.
    bool noteSaveInProgress();
    // The same before anything the records are of is written: throws
    // NoteNotWritten when the note could not be, a full stick in its type
    // (isStickFull()). A save cut off without it would leave a stick half
    // written, and Undo Last Save not offered for it once Seabass starts
    // again. What to do is the save loop's to say: after the commit the
    // save has landed all the same.
    void noteBeforeWriting();
    // Undo Last Save, before it writes: the records it restores go into
    // that note, so an undo that never finishes is offered again. False
    // when the note could not be written and the one on the stick does not
    // name them all: cut off then, the undo would not be offered again, so
    // it does not begin (#591). Named there already, after a save that was
    // cut off, it may go on.
    // `ofUnfinishedSave`: the undo, or Carry On's put-back, of a save that did
    // not finish. Should it go back whole, the note goes on naming these
    // records, also where the pull had taken or damaged it (#600).
    [[nodiscard]] bool noteUndoInProgress(std::vector<std::string> recordIds, bool ofUnfinishedSave = false);
    // Why the last note was not written: the stick is full.
    bool noteFoundStickFull() const;
    // The save wrote nothing, or went back whole: the note is again what
    // it was before, an earlier interrupted save's or none.
    void noteAsBeforeSave();
    // The save goes on without an undo copy, to make room (#471).
    void goOnWithoutUndoCopy() { m_withoutUndoCopy = true; }
    bool wentWithoutUndoCopy() const { return m_withoutUndoCopy; }
    // Called by such a save before it removes something for good; does
    // nothing in one that has its copy, whose note names it already. An
    // earlier save that never finished is not offered from here on: its undo
    // would bring back libraries that may name what is gone, and read as this
    // save's. Throws when its note cannot be taken off the stick, with nothing
    // removed yet. A note that cannot be read stays: nothing is offered by it.
    void aboutToRemoveForGood();
    // It has, or was about to: what an earlier save's undo goes by is over.
    bool removedWithoutUndoCopy() const { return m_removedWithoutUndoCopy; }
    // The note names this save: it may have left something on the stick.
    bool noteStands() const { return m_noteStands; }
    // releaseAutomaticBackupsIfTight() let a record go that this undo
    // restored from: it cannot be pressed again.
    bool undoRecordsReleased() const { return m_undoRecordsReleased; }
    // The note this save found could not be read, and this save's has
    // replaced it: what it named is not known.
    bool replacedUnreadableNote() const { return m_replacedUnreadableNote; }
    // An earlier save of the same click did. Set before the save runs.
    void setReplacedUnreadableNote(bool replaced) { m_replacedUnreadableNote = replaced; }

    // What Undo Last Save compares at its press (#413). A file this save
    // put in place with these bytes, as Seabass's writers told it (see
    // writeObserver()) or a change that copied it says: the hash of every
    // byte, that of its first and last MB (an audio file of 2 MB or
    // more), and its size and time once in place. The last write wins.
    struct WrittenFile
    {
        std::string whole;
        std::string ends;
        std::uintmax_t size = 0;
        std::filesystem::file_time_type modified{};
        std::string path;
    };
    // A file this save removed or moved, its bytes no longer what was
    // noted: the end of the save reads it as it is.
    void forgetWrittenFile(const std::string &path);
    // The write observer's: `path` is about to get bytes of this whole
    // SHA-256, and has got them (CutOffWrites, #413). `size`: how many bytes
    // they are, where the caller knows it (isOwnFile()).
    void noteWriteBegun(const std::string &path, const std::string &whole,
                        std::optional<std::uintmax_t> size = std::nullopt);
    // Seabass wrote `path` just now, or is about to have SQLite do so.
    void noteMayBeWritten(const std::string &path);
    // For a change that tells the DurableWriteObserver of every write to a
    // library file, as an undo does: one still there and not told of was not
    // written by it. A removal is not told of, so a file that another program
    // made anew after it counts as not written, too. Not for a change that
    // writes libraries in a DurableWriteBatch: that tells only once all its
    // renames worked.
    void noteEveryWriteIsTold() { m_everyWriteIsTold = true; }
    CutOffWrites cutOffWrites() const;
    void noteWrittenFile(const std::string &path, const std::string &whole, const std::string &ends);
    std::optional<WrittenFile> writtenFile(const std::string &path) const;
    // `path` gets a file of this save's only where nothing has its name, and
    // noteWrittenFile() says when it did (BackupTarget::onlyWhereFree). A
    // rollback leaves any other file there as it is (leftInPlace(), #583).
    void noteOnlyWhereFree(const std::string &path);
    // Whether such a place holds a file that is not this save's, or may not
    // be, as it could not be read.
    bool holdsAnothersFile(const std::string &path) const;
    // `path`, backed up by this save, was found to be another program's by
    // the time it was to be written, and stays as it is (#625): what it holds
    // is not this save's, so Undo Last Save asks before it goes over it.
    void noteFoundAnothers(const std::string &path);
    bool wasFoundAnothers(const std::string &path) const;
    // Every file noted written, by normalizedPathKey, with its time as
    // it is now (asked at the end of the save, under its lock: a restore
    // puts a file's recorded time back after writing it).
    std::map<std::string, std::filesystem::file_time_type> writtenTimes() const;
    // Asked for by a put-back whose writes the session needs the times of
    // (Carry On's, #413): only then does the end of the save ask them.
    void keepWrittenTimes() { m_keepWrittenTimes = true; }
    // Carry On's save (#413): the first half's fingerprints, each compared
    // with its file before this save first protects (and so writes) it.
    // One that differs is in changedBeforeWriting(): the save goes on, and
    // the session keeps that file marked changed for Undo Last Save.
    void checkBeforeWriting(UndoFingerprints fingerprints) { m_checkBeforeWriting = std::move(fingerprints); }
    const std::set<std::string> &changedBeforeWriting() const { return m_changedBeforeWriting; }
    // Those that could not be read or told about then (#413).
    const std::set<std::string> &unknownBeforeWriting() const { return m_unknownBeforeWriting; }
    bool keepsWrittenTimes() const { return m_keepWrittenTimes; }
    // Told every durable write of the thread the save runs on.
    infrastructure::DurableWriteObserver *writeObserver();
    // Every file this save's records name (copied, noted absent, moved
    // from or to), in the order first named, from memory.
    const std::vector<std::string> &recordFiles() const { return m_recordFiles; }
    // Each file a rollback copied back as it was: its time before this save
    // first wrote it, and its time once put back (a copy has a new one).
    // The bytes are those of `before`, so Undo Last Save of an earlier save
    // may take the new time for the old (#413).
    struct PutBackTime
    {
        std::string path;
        std::filesystem::file_time_type before{};
        std::filesystem::file_time_type after{};
    };
    std::vector<PutBackTime> putBackTimes() const;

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
    // Records an earlier save made that belong to the same click, in the
    // order it made them: the second half of a save in two halves spares
    // the first half's when the stick is tight, and names them first in
    // the stick's note of a save in progress, as Undo Last Save restores
    // both. Set before the save runs.
    void spareBackupsOfThisClick(std::vector<std::string> ids) { m_spareOfThisClick = std::move(ids); }
    // The records Undo Last Save restores as the save starts (the
    // session's last save), read when Save is pressed: what a prune of old
    // backups inside this save must leave alone. Set before the save runs.
    void setBackupsUndoMayNeed(std::vector<std::string> ids) { m_undoMayNeed = std::move(ids); }
    const std::vector<std::string> &backupsUndoMayNeed() const { return m_undoMayNeed; }
    // The places on the stick a change staged beside Free Up Space reads
    // when it is saved (PendingChange::stickPlacesNeeded), read when Save
    // is pressed: Free Up Space removes nothing at or under one (#471).
    void setPlacesStagedChangesNeed(const std::vector<std::string> &places)
    {
        m_stagedNeed = application::PathsAtOrUnder(places);
    }
    bool stagedChangeNeeds(const std::string &place) const;
    // Whether the stick went away since the save began to write (#232):
    // what is still to be done on it is not done, and a change that may
    // skip says so instead of counting the files it could not reach as
    // failed or, worse, as already gone. `check` is asked from the save's
    // thread; the session sets it once the save holds the stick. It
    // answers as the device monitor knows it: a file tried in the moment
    // between the stick going and the monitor saying so is counted by
    // what the filesystem answered.
    void setStickWentAway(std::function<bool()> check) { m_stickWentAway = std::move(check); }
    bool stickWentAway() const { return m_stickWentAway && m_stickWentAway(); }
    // Whether the device monitor saw the stick go since the save began to
    // write, back by now or not (#619). Set by the session.
    void setStickWasPulled(std::function<bool()> check) { m_stickWasPulled = std::move(check); }
    // Asked at the end of a save that went through: whether its stick went
    // before its last step (#619). What was still to be written, removed or
    // flushed then may not be done, and a file looked for since reads as
    // absent. Once true it stays so.
    bool stickWentBeforeTheEnd();
    // The strong id of the stick at that place now, "" for one not known
    // for certain; nullopt where nobody can say (no lookup set, or the save
    // is being ended). Asked from the save's thread; the stick list lives
    // on the GUI thread, so the session's lookup asks it there.
    void setStickIdentityLookup(std::function<std::optional<QString>(const QString &root)> lookup)
    {
        m_stickIdentityLookup = std::move(lookup);
    }
    std::optional<QString> stickIdentityAt(const QString &root) const
    {
        return m_stickIdentityLookup ? m_stickIdentityLookup(root) : std::nullopt;
    }
    // Whether another part of the unit of the change running has landed
    // (PendingChange::unitKeys()), so that this one lands as well, a cancel
    // or not. Set by runSaveLoop().
    void setUnitBegun(std::function<bool()> begun) { m_unitBegun = std::move(begun); }
    bool unitBegun() const { return m_unitBegun && m_unitBegun(); }
    // Test seam: the version that measures reads `space` instead. A test
    // whose saves must keep their records (save_backup_discard_under_lock_test's
    // setup) would otherwise see them released whenever the disk its
    // scratch stick lives on is nearly full, as a developer's often is.
    void setMeasuredSpaceForTesting(const infrastructure::backup::StickSpace &space) { m_spaceForTesting = space; }
    // Test seam, process-wide: the space every SaveContext without its own
    // pin reads instead of measuring. For tests that save through
    // LibraryEditSession, which makes its own SaveContext out of the
    // test's reach. nullopt (the default) measures, as production does.
    static void setDefaultMeasuredSpaceForTesting(const std::optional<infrastructure::backup::StickSpace> &space);

    // Where the copies of the files a change is about to write go (#401):
    // the cache folder on the computer's disk, "seabass/checkpoints", not the
    // temporary folder, which is memory on many Linux systems. The temporary
    // folder only when the cache one cannot be made. Each save's own folders
    // in it are removed when the save is over.
    static std::filesystem::path checkpointFolder();
    // The folders of saves whose program is gone (it crashed), in the cache
    // folder and in the temporary one, where earlier versions put them. A
    // folder of a program still running (a second Seabass) is left alone.
    // Never throws; called when Seabass starts.
    static void removeStaleCheckpointFolders() noexcept;
    // Test seam, process-wide: the folder checkpointFolder() answers with.
    // Empty (the default) is production's.
    static void setCheckpointFolderForTesting(const std::filesystem::path &folder);

    // What earlier saves measured of this stick's writing in this port,
    // and the Performance page's read speed, for FormatWriteSession's
    // choice between writing a database directly and through a scratch
    // copy. Empty (the default) leaves every figure to the estimates.
    struct StickWriteCosts
    {
        domain::MeasuredWriteCosts measured;
        std::optional<double> readBytesPerSec;
    };
    void setStickWriteCosts(const StickWriteCosts &costs) { m_writeCosts = costs; }
    const StickWriteCosts &stickWriteCosts() const;
    // Test seam, process-wide, as setDefaultMeasuredSpaceForTesting():
    // the costs every SaveContext reads instead of its own.
    static void setDefaultStickWriteCostsForTesting(const std::optional<StickWriteCosts> &costs);

    // What this save measured of the stick's writing, recorded after it
    // (stick_write_costs.hpp). Only what crossed the stick counts: a
    // scratch copy's commit of at least kMeasuredWriteMinBytes, a
    // playlist edit written straight into the stick's database,
    // OneLibrary's fold after such edits. Not an Undo archive: its bytes
    // are read from the stick, deflated and written back, maybe while a
    // scratch copy is read too, so its rate is no write speed, and a
    // route that takes it in parallel or not would move the figure the
    // "Writes slowly" badge compares.
    static constexpr std::uintmax_t kMeasuredWriteMinBytes = 1024 * 1024;
    struct WriteMeasurements
    {
        std::uintmax_t writeBytes = 0;
        double writeSeconds = 0.0;
        double engineEditSeconds = 0.0;
        int engineEdits = 0;
        double oneLibraryEditSeconds = 0.0;
        int oneLibraryEdits = 0;
        double foldSeconds = 0.0;
        int folds = 0;
    };
    const WriteMeasurements &writeMeasurements() const { return m_measured; }
    // A scratch copy's commit: `bytes` written to the stick in `seconds`;
    // smaller writes are left out, their time is mostly the filesystem's
    // own bookkeeping. Not for one that waited for another program to let
    // go of the file: that says nothing of the stick.
    void noteWriteMeasured(std::uintmax_t bytes, double seconds);
    void noteFoldMeasured(double seconds);
    // An Engine playlist edit written straight into the stick's m.db:
    // started when the change takes the save's Engine session
    // (sharedFormatWriteSession()), done when it counts its item.
    void noteEngineEditStarted();
    void noteEngineEditDone();
    // The change running wrote a playlist edit straight into the stick's
    // exportLibrary.db.
    void noteOneLibraryEditDirect() { m_changeOneLibraryDirect = true; }
    // The change running does the work of many: its time says nothing of
    // what one edit costs, so it is not measured.
    void noteWorkOfMany() { m_changeWorkOfMany = true; }
    // The save loop, after a change that landed: `seconds` it took,
    // checkpoints included. What of it was neither an Engine edit nor
    // time that was no edit (a backup, a wait for the undo copy, a big
    // write) counts as its OneLibrary edit, when it made one. A change
    // that waited for another program's open file is not measured.
    void noteChangeMeasured(double seconds);
    // Seconds of the change running that were no edit of its own: a
    // backup it made, its wait for the undo copy and that copy's
    // registration, a big write. Nothing outside a change.
    void noteChangeTimeNotEdit(double seconds);

    // Backs `file` up under `label` unless this save already did; records
    // the backup for undo. Returns true when a backup was made now.
    bool backupOnce(const std::string &file, const std::string &label);
    // backupOnce(), and when `file` is not there, notes it absent in the
    // label's record instead of skipping it silently: the save creates it
    // (a side store it is the first to write), and Undo Last Save then
    // removes it (BackupTarget::removeOnRestoreIfAbsent, which filesToBackup
    // declares; this covers a file a change could not declare up front).
    // Returns true when a backup or an absent note was made now. Either
    // way the caller may write `file` straight onto the stick once this
    // returns: a file in the undo copy running alongside waits for that
    // copy here (joinUndoCopy(), which throws when the copy failed).
    bool backupOnceRemovable(const std::string &file, const std::string &label);
    // Backs every target up in one pass, grouped by label, before the save
    // applies anything. One archive per label rather than one append per
    // file, so a 201-cue save pays one durable write instead of 201 -- and
    // the whole backup is on the stick before the first live file is
    // touched, which the per-item path could not promise.
    // `tickProgress`: tick progress() through the undo copy's units, one
    // per FilesystemBackupStore::CopyChunkBytes a file holds, rounded up
    // and at least one (#345), from 0, as the first stretch of the save's
    // one bar (#58). The save loop announces the bar, with
    // countBackupUnits() in its total, before calling this, and passes
    // that total as `progressCap`, so a file that grew since the count
    // cannot tick the bar past it; without one, the count made here caps.
    // A backup made in the middle of the item loop must not tick at all,
    // or the items' own count would move under it.
    void backupAllNow(const std::vector<BackupTarget> &targets, bool tickProgress = false,
                      std::optional<std::uint64_t> progressCap = std::nullopt);
    // backupAllNow(targets) on a thread of its own, for a save whose live
    // files are written only from local scratch copies until its commit:
    // the undo copy is taken from the stick while the changes are applied
    // to the copies, instead of before them. Same records, same files,
    // same labels; only when they are registered moves, to joinUndoCopy().
    // Until then backupOnce() of a file being copied protects it for the
    // change and goes no further, and everything that would write the
    // stick, read the records or use the store joins first: the stick's
    // own files are not written before the undo copy is complete, exactly
    // as before. Nothing ticks progress() until the join, which ticks the
    // files at once. Returns false, having changed nothing, when it does
    // not run alongside: this save holds a record already (an addition to
    // it is the ordinary path's), or no thread could be had. The caller
    // copies the ordinary way then. A copy that fails throws from the join.
    bool startUndoCopyInBackground(const std::vector<BackupTarget> &targets);
    // Waits for an undo copy startUndoCopyInBackground() began, and
    // registers its records as backupAllNow() would have. Throws "could
    // not back up before saving: ..." when it failed, after removing the
    // records it had made; every later join answers the same. One that
    // met a file another program has open is taken again here instead,
    // where the save waits for that program and says so. A no-op when none
    // is running.
    void joinUndoCopy();
    // Tests: the undo copy running alongside waits this long before it
    // copies anything, so what the save does meanwhile is certain to come
    // first. Zero, the default, waits not at all.
    static void setUndoCopyDelayForTesting(std::chrono::milliseconds delay);
    // How many bytes the start of that copy may hash instead of
    // infrastructure::WholeFileStampBudget; none, that.
    static void setUndoCopyHashBudgetForTesting(std::optional<std::uintmax_t> bytes);
    // How many progress units backupAllNow(targets) would tick through:
    // the targets and their WAL sidecars, each file once, less what this
    // save already backed up, and a file larger than one chunk counts
    // once per full FilesystemBackupStore::CopyChunkBytes of it, the same
    // rule the store ticks with (#345). The same rule backupAllNow()
    // applies, so the progress total announced from this is what it ticks
    // to.
    std::uint64_t countBackupUnits(const std::vector<BackupTarget> &targets) const;
    // What the stick has to have free before a save writes the files of
    // `targets`, so that they can all be put back (#470).
    //
    // Reckoned in infrastructure/backup/save_room.hpp, for seabass-cli too: 0
    // without a database among them, and without new audio files, which an
    // import counts itself.
    static std::uint64_t roomToPutBack(const std::vector<BackupTarget> &targets);
    // That and the undo copy: what a save of `targets` asks before it starts.
    // Also for an import, which copies its audio files first and must not be
    // refused after that.
    static std::uint64_t roomToSave(const std::vector<BackupTarget> &targets);
    // Set when the stick has less than that free now. `withUndoCopy`: the
    // undo copy is still to come, counted at the files' own size.
    // A stick that cannot be measured is not short: a write that fails says so.
    struct ShortOfRoom
    {
        std::uint64_t needed = 0;
        std::uint64_t free = 0;
    };
    std::optional<ShortOfRoom> shortOfRoomToPutBack(const std::vector<BackupTarget> &targets,
                                                    bool withUndoCopy = false) const;
    // The same for the undo copy of a save that writes no database too
    // (#471). Not set either when the stick seems to have the room: one that
    // was found full can go on refusing.
    std::optional<ShortOfRoom> shortOfRoomForUndoCopy(const std::vector<BackupTarget> &targets) const;
    // What that was asked for, before the first change is applied. A file
    // backed up later that is not among them was missing in some change's
    // filesToBackup(): it is written to the log and kept in the list, and
    // is copied inside a change only while the room to put the save back is
    // left after it. Throws "no space left" otherwise, so the save goes back
    // while it can.
    void countedForRoom(const std::vector<BackupTarget> &targets);
    const std::vector<std::string> &undeclaredFiles() const { return m_undeclared; }
    // What has to stay free while the changes are applied: the largest file's
    // copy as it is put back, and a little. 0 where nothing was counted.
    std::uint64_t roomKeptForPutBack() const { return m_roomKept; }
    // Throws away the records this save took, for the one case where
    // they are certainly not wanted: the save failed and rollBackSave()
    // put everything back, so they are backups of a stick that never
    // changed. Round 5 found one on a stick too full for the save to
    // proceed -- a complete record, backup.zip and manifest, taking
    // space that the save had just refused for want of. NOT called after
    // a save that landed or was cancelled (its backup is the way back
    // from what landed) or when the rollback left anything behind (then
    // it is the only way back).
    // Never an older record: it goes by m_recordByLabel alone, which holds
    // only the records this object made, each in a folder that was not there
    // before (FilesystemBackupStore::makeRecord()). Each half of a click,
    // each put back and each undo has a SaveContext of its own, and what an
    // earlier one made comes in only as names to spare or to restore. Nor
    // does another record need one that goes: each holds whole files.
    void discardBackupsTakenThisSave();
    // The id of the backup this save made for `file` (empty if none yet),
    // for records that want to name it (the pending-deletion manifest).
    std::string backupIdOf(const std::string &file) const;
    // The ids of the backup records this save has made so far: what a
    // prune of old backups inside this very save must leave alone.
    std::vector<std::string> backupIdsOfThisSave() const
    {
        std::vector<std::string> ids;
        for (const UndoableBackup &backup : m_backups) {
            ids.push_back(backup.id.toStdString());
        }
        return ids;
    }
    // Notes, in this save's record under `label`, that the change about to
    // run moves the file at `from` to `to` (#103), so that Undo moves it
    // back (FilesystemBackupStore::recordMoved) and so that a change or a
    // save that fails after it moves it back too (rollBackChange(),
    // rollBackSave()). Called BEFORE the move: a note of a move that then
    // did not happen is nothing to undo. Notes the file's size too, so
    // neither Undo nor a rollback moves another file put at `to` since.
    // Throws when the file at `from` cannot be measured or the record
    // cannot be written, which fails the change before it has moved
    // anything. `namedBefore`: the libraries that name `to` already (#645). A
    // change that moves a song has to give them: without any, Undo takes the
    // move for one of an earlier Seabass and moves the song back even where a
    // newer library lists it. Only a file no library lists may go without.
    void noteMoved(const std::string &from, const std::string &to, const std::string &label,
                   const std::vector<application::LibraryNamingPlace> &namedBefore = {});
    // Renames `file`, whose bytes cannot be read and so cannot be backed
    // up, to a free name beside it, so that a new one can take its place
    // (#362). Undo, and a change or save that fails, removes the new one
    // and gives this one its name back; nothing of it is written over.
    // Returns the new name. Throws when it cannot be noted or renamed,
    // with the file where it was, and for a file this save wrote itself:
    // what goes bad that soon is the stick, not the file.
    std::string setAside(const std::string &file, const std::string &label);
    // A file this change moved from `from` to `to` whose note is held
    // elsewhere already (the pre-restore record of an Undo's own restore):
    // moved back when the change or the save fails, like noteMoved()'s,
    // with no record written. Called AFTER the move, by the change that
    // made it.
    void noteMovedForRollback(const std::string &from, const std::string &to, std::uintmax_t sizeBytes);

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
    // copied, which fails the change before it has written anything; and
    // when a file copied earlier changed while a copy waited for another
    // program (m_copied). What such a call copied is dropped, so that no
    // rollback writes it over the other program's change.
    void beginChange(const std::vector<BackupTarget> &declared);
    void protectForThisChange(const std::string &file);
    // The same for a file an undo replaces or removes, which goes on when
    // the file is damaged on the stick and cannot be copied (#295): nothing
    // the undo does can lose what does not read, and it may be what mends
    // it. Returns the files it has no copy of, the database's sidecars
    // too. A rollback never removes or empties one of those: still damaged,
    // it was not written; written since, it stays, and the rollback says
    // it is not complete. A file that does not read for another reason
    // (another program has it open) throws as above.
    std::vector<std::string> protectForUndo(const std::string &file);
    // The copies taken for a rollback so far, and to forget those taken
    // since: a change that stops before its first write has nothing to put
    // back, and what another program wrote meanwhile is not gone over.
    struct Copies
    {
        std::size_t ofChange = 0;
        std::size_t ofSave = 0;
    };
    Copies copiesSoFar() const;
    void forgetCopiesSince(const Copies &before);
    // Writes to `liveFile` land in `writtenFile` for the rest of this save
    // (a scratch copy), so that is the file a failed change must put back.
    void redirectWrites(const std::string &liveFile, const std::string &writtenFile);
    // Called right before the scratch copy of `liveFile` is made, and
    // redirectWrites() once it is: until the commit nothing of this save
    // writes `liveFile`, so whatever changes it is another program (#271).
    void beforeScratchCopy(const std::string &liveFile);
    // Puts the scratch copy in place of `liveFile`, unless another program
    // changed that since. False as copyFileDurablyAtomic() says it, and the
    // rollback then leaves `liveFile` to that program.
    bool commitScratchCopy(const std::string &scratchFile, const std::string &liveFile);
    // " (m.db-wal could not be looked at)", when that is why the last such
    // replace was not made; else nothing. For the end of a message.
    std::string notLookedAtNote() const;
    // This save writes `liveFile` itself although it has a scratch copy
    // that is not committed (a writer made on the wrong file): its changes
    // are the save's own from here on, and a rollback takes them back.
    void noteWrittenBesideScratch(const std::string &liveFile);
    // Whether another program was seen to change `path`, or the database it
    // belongs to, during this save: it is left as it is then.
    bool changedByOthers(const std::string &path) const;
    // Whether one of `files` is so without proof: another program had it
    // open with no sharing and may have changed it (#543). What is said then
    // does not claim more.
    bool onlyMayHaveChanged(const std::vector<std::string> &files) const;
    // Where a write to `liveFile` has to go: `liveFile` itself, or the
    // scratch copy a redirect points at. A change that opens a file by
    // path of its own -- rather than through a writer this class hands out
    // -- has to ask, or it writes the live file behind the redirect and
    // the scratch lands on top of its work at the end of the save.
    std::string writeTargetFor(const std::string &liveFile) const;
    // `done`: the change landed and did what it was for (not skipped, not
    // left alone); the save loop says which (onThisChangeEnd()).
    void endChange(bool done = true);
    // Closes every shared() writer, then puts back every file this change
    // protected and moves back every file it moved. Returns the first file
    // that could not be put back. `skipped`: the save goes on past this
    // change (a damaged Engine row, #107), and the log says so.
    std::optional<QString> rollBackChange(bool skipped = false);
    // hook(true) once a change has landed, hook(false) once it was rolled
    // back.
    void onChangeEnd(std::function<void(bool landed)> hook);
    // For the change running now only: hook(true) when it ends having done
    // what it was for, hook(false) when it was skipped, left alone or
    // rolled back. Run once, then dropped. What a change keeps for the
    // end of the save (the cue origins records, cue_origins_save.hpp)
    // joins it only when the change was done.
    void onThisChangeEnd(std::function<void(bool done)> hook);

    // This save is going back whole: from here no scratch copy commits
    // (FormatWriteSession asks), and the save loop calls rollBackSave()
    // once the finish hooks have closed what they hold. Set by the save
    // loop when a change failed, or when a finish hook's commit did.
    void markSaveFailed() { m_saveFailed = true; }
    bool saveFailed() const { return m_saveFailed; }
    // Throws StickDidNotTakeIt when a flush on this save's stick failed
    // since the save began. Not for one that failed or goes back already.
    // `nothingWritten`: no file of the stick's own was written yet.
    void stopIfAFlushWasLost(bool nothingWritten = false) const;
    // Whether one did, the rollback's own included.
    bool aFlushWasLost() const { return m_stickWrites && m_stickWrites->lostFlushes() > 0; }
    // NotTaken with why, and what to do first; neither ends its sentence.
    std::string notTakenText() const;
    std::string replugText() const;
    // Whether this save has a backup to go back to.
    bool hasBackups() const { return !m_backups.empty(); }
    // Why an undo refused before writing (RestoreBackupsChange::apply()),
    // carried into SaveLoopResult.
    // NewerWork: a file the undo would put back holds what was written
    // since the save (#413). CannotCheck: one could not be read, or could
    // not be told apart from a changed one; the offer stays.
    // AskFirst: files after a cut-off run that match none of Seabass's own
    // states but may be its own (undoAsk()); the undo goes on over them
    // only after a yes (#413).
    // StickFull: not even its note could be written (#591).
    // OtherLibrary: a library that was not part of the save uses a song the
    // undo would remove, or does not read (#640); the offer stays.
    enum class UndoRefusal { None, RecordsGone, StickGone, NewerWork, CannotCheck, AskFirst, StickFull, OtherLibrary };
    void setUndoRefusal(UndoRefusal why) { m_undoRefusal = why; }
    void setUndoAsk(UndoAsked asked) { m_undoAsk = std::move(asked); }
    // The undo goes on over files the person said yes to (#413).
    void noteWentOverAYes() { m_wentOverAYes = true; }
    bool wentOverAYes() const { return m_wentOverAYes; }
    const UndoAsked &undoAsk() const { return m_undoAsk; }
    UndoRefusal undoRefusal() const { return m_undoRefusal; }
    // Closes every writer at the end of a save, before anything notes how it
    // left its files. On Windows the time of a database on FAT moves again as
    // the connection that wrote it closes, and Undo Last Save would take that
    // for another program's write (#521). Nothing of the save may use shared()
    // or sharedForWholeSave() after it.
    void closeWriters();
    // Closes every writer, then puts every file this save wrote back as it
    // was before the save: the copy the first change to protect it took. A
    // scratch copy is not among them; it never reached the stick, or, when
    // its commit landed before another failed, the live file it replaced
    // is (the copy beginChange() took before the redirect, kept for this).
    // No write-ahead log is folded afterwards: a database and its sidecars
    // go back together, as they were. Returns the first file that could not
    // be put back; the save's backup records are then the way back.
    //
    // Neither this nor rollBackChange() writes over or removes a file
    // another program changed while the save waited for an open file
    // (#271): it stays as it is, is named in what they return, and the
    // rest goes back. A database and its sidecars count as one file.
    std::optional<QString> rollBackSave();
    // After a rollBackSave() that returned something: the files it left to
    // another program, when they are all that did not go back.
    QString onlyLeftToOthers() const { return m_onlyLeftToOthers; }
    // Whether another program only may have changed one of those left to it.
    bool othersOnlyMayHaveChanged() const;
    // The files the last rollback found where this save was to put its own
    // and that are not its own (another program's, or damaged as the stick
    // was pulled), and left there (noteOnlyWhereFree()). Not something that did not go
    // back. Empty for none.
    QString leftInPlace(bool *plural = nullptr) const;
    // And the files it could not put back on a stick that is there, by what
    // they are: they may still hold what the save wrote. Empty for none.
    QString notPutBack() const { return m_notPutBack; }
    // One of them, because another program had it open to the end.
    bool putBackHeldOpen() const { return m_putBackHeldOpen; }
    // The libraries another program wrote that still have Seabass's log of
    // the older one beside them: it could not be moved. Empty for none.
    QString olderLogsBeside(bool *plural = nullptr) const;
    // The same where the log may be that program's own, so it was left there;
    // not a library olderLogsBeside() names. Neither names one whose log was
    // seen to be that program's.
    QString maybeOlderLogsBeside(bool *plural = nullptr) const;
    // At the end of a save that landed (#514): the databases of this save
    // another program changed while one of its waits looked
    // (changedByOthers()). Seabass's own log is moved away from one as a
    // rollback does (setAsideMixedSidecars()) only where it is sure the log
    // is the save's and not the database's as it is now: where that program
    // was seen to have the database to itself. Anywhere else a log of the
    // save's stays, as a program that shares the database through SQLite may
    // have played it in already, and is said (logsStayBesideOthers()).
    // Closes the writers first, as closeWritersBesideOthers() does, and only
    // then is anything moved, as Windows refuses to rename an open file.
    // Looks at nothing anew: what the waits saw is what it acts on.
    struct ChangedByOthers
    {
        std::vector<std::string> databases;
        std::vector<std::string> setAside;  // the .seabass-stale files made
    };
    ChangedByOthers setAsideLogsOfLibrariesChangedByOthers();
    // A writer that can keep its own connections from checkpointing as they
    // close (OneLibraryCueWriter::leaveLogAlone()) says how, for the
    // database it writes (#514). `leave` is false when that did not take.
    void noteLogLeftAloneBy(const std::string &dbPath, std::function<bool()> leave);
    // Before the connections of the writer of `dbPath` close in a database
    // another program changed: no checkpoint from them, by the way that
    // writer noted. Said if that did not take (logsNotKeptOut()).
    void leaveLogAloneOf(const std::string &dbPath);
    // What #514's warnings say, by what the libraries are; empty for none.
    // Libraries another program changed that a connection of the save's may
    // have checkpointed its log into as it closed, as nothing kept it from
    // that: they may be damaged.
    QString logsNotKeptOut(bool *plural = nullptr) const;
    // Libraries another program changed with a change log still beside them
    // that may hold the save's frames: olderLogsBeside() and
    // maybeOlderLogsBeside() included, or only those a rollback did not
    // already name that way (`newOnly`).
    QString logsStayBesideOthers(bool newOnly = false, bool *plural = nullptr) const;
    // exportLibrary.db whose log holds what this save and the other program
    // both wrote: it stays, and a player does not read it.
    QString sharedLogsBesideOthers() const;

    // Sees what other programs change during the waits of this save; the
    // save loop has one from start to end.
    class WaitWatch : public infrastructure::OpenFileWaitWatcher
    {
    public:
        explicit WaitWatch(SaveContext &ctx) : m_ctx(ctx) { m_ctx.m_waitWatch = this; }
        ~WaitWatch() override { m_ctx.m_waitWatch = nullptr; }
        void begins(const std::vector<std::string> &files) override;
        bool changed(bool seen) override;
        void ends(bool done) override;
        // A stick that goes during a wait changes no file. When it is back,
        // this compares what could not be compared without it; before a
        // rollback writes anything. False while the stick is still away, and
        // then nothing may be written: another may be in its place by then.
        bool settle();
        bool stickIsThere() const override { return m_ctx.stickIsThere(); }
        bool mayTry() const override { return !m_unsettled && !m_cannotTell && !m_ctx.stickWent(); }
        void olderLogStayed(const std::string &log, bool sure) override;
        bool changedByAnother(const std::string &file) const override;
        bool onlyMayHaveChanged(const std::string &file) const override;

    private:
        struct Stamp
        {
            std::string path;
            bool head = false;    // its first bytes count too
            bool own = false;     // a file the wait is for
            bool ownSet = false;  // or of the same database
            // Another program had it with no sharing: at the stamp, or since
            // for a database. A log also when it was let go of right after.
            bool heldAlone = false;
            infrastructure::ContentStamp before;
        };
        void stamp(bool analysisFiles);
        // Notes the ones that changed; true when there was one. Notes none
        // without the stick, and is then unsettled.
        bool compare(const std::function<bool(const Stamp &)> &which);
        // Before the stamps go or a file counts as changed: which logs are of
        // an older database than the one there now (m_olderLogs).
        void noteHolds();
        void noteOlderLogs(const std::vector<std::string> &changed);
        // One held at the first look and not known to be as before (#543).
        void noteMayBeChanged(const Stamp &database);

        SaveContext &m_ctx;
        std::set<std::string> m_files;  // normalizedPathKey
        std::set<std::string> m_sets;
        std::vector<Stamp> m_stamps;
        std::chrono::steady_clock::time_point m_began;
        bool m_allStamped = false;
        bool m_unsettled = false;
        bool m_waiting = false;  // between begins() and ends()
        bool m_cannotTell = false;  // one of the last compare() could not be looked at
    };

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
        // The skips left alone as still to do (ChangeOutcome::leaveAlone):
        // not done, whatever appliedIds says.
        QStringList leftAloneIds;
        // PendingChange::itemKeysLeftAlone() of every applied change that
        // was not skipped: items not done in a change that did the rest.
        std::set<std::string> itemKeysLeftAlone;
        // No change failed, the save was not cancelled, and the commit
        // landed.
        bool succeeded = false;
        // PendingChange::rekordboxWrites() of every applied change that
        // was not skipped, in the order they were applied.
        std::vector<RekordboxWrite> rekordboxWrites;
        // #368 S3: the genres both libraries hold after the commit
        // (GenresAfterCommit: every agreed track, the keys changed and not
        // read back, whether this save changed a genre). The record writers
        // (recordOriginLedger, RecordRekordboxBaselineChange) write a new
        // record when `changed`, then g through rewriteRecordedGenres.
        //
        // Filled by runSaveLoop before the hooks, from every library read
        // after the commit (genres_after_commit.hpp), and only where the
        // record needs it: the save wrote a genre, is the Sync that writes
        // the record, or found the record not current or not in step; and
        // only with a record on the stick or one this save writes.
        // Elsewhere only `changed`, and the record carries its genres as
        // they are. When the read throws: nothing agreed, every written
        // file unknown, and a warning. Empty when the save went back.
        infrastructure::local::GenresAfterCommit genres;
        // The My Tags both sides have after the commit (#369), from
        // readTagsAfterCommit(); nullopt for a save that has nothing to say
        // of them. Written with the genres, after a new record: only a Sync,
        // which writes one, gives them.
        std::optional<infrastructure::local::TagsAfterCommit> tags;
    };
    // How a Sync reads back the My Tags its save left on both sides. Run once
    // after the commit, before the after-commit hooks, on the save's thread;
    // not after a save that went back, nor where another program wrote a
    // library meanwhile. Where it is not run or throws, the tags recorded
    // before stay, and so does the note that they were being changed
    // (noteTagsBeingWritten()): the next Sync then asks.
    using TagsReader = std::function<infrastructure::local::TagsAfterCommit()>;
    void readTagsAfterCommit(TagsReader reader) { m_tagsReader = std::move(reader); }
    const TagsReader &tagsReader() const { return m_tagsReader; }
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
    // Whether the record has every change Seabass made, as this save left
    // it (RekordboxBaseline::authorUnknown); no unless said.
    void noteRecordInStep(bool inStep) { m_recordInStep = inStep; }
    bool recordInStep() const { return m_recordInStep; }
    // The second half of one click: Undo Last Save takes back the first too.
    void noteUndoneWithTheSaveBefore() { m_undoneWithTheSaveBefore = true; }
    bool undoneWithTheSaveBefore() const { return m_undoneWithTheSaveBefore; }

    // A sentence for the save's summary, beside its count: what part of
    // the save did that the count's unit cannot say (the beat grids and
    // waveforms a sync copied along with the tracks it wrote). Added by an
    // after-commit hook, from the changes that landed, so a save that went
    // back says nothing; runSaveLoop() hands them on in SaveLoopResult.
    //
    // A note is something the user has to read: a save with one is told
    // in the summary dialog, even when the page would have said a whole
    // save with its toast.
    void addSummaryNote(const QString &note) { m_summaryNotes << note; }

    // "Written, could not be checked" notes from OneLibrary writes whose
    // post-commit read-back could not be made (#161): recorded through the
    // shared writer's handler while a change applies -- the writer returns
    // normally, it does not throw out of the change -- and read by the
    // save loop after apply() returns, to say so in the summary.
    void noteOneLibraryWrittenUnchecked(const QString &detail) { m_oneLibraryWrittenUnchecked << detail; }
    QStringList takeOneLibraryWrittenUnchecked()
    {
        QStringList taken;
        taken.swap(m_oneLibraryWrittenUnchecked);
        return taken;
    }

    // Hot cue bank links a OneLibrary cue write dropped with the cue they
    // held (#452), recorded the same way and read by the save loop after
    // apply() returns, to say so in the summary.
    void noteOneLibraryBankLinkDropped(const QString &detail) { m_oneLibraryBankLinksDropped << detail; }
    QStringList takeOneLibraryBankLinksDropped()
    {
        QStringList taken;
        taken.swap(m_oneLibraryBankLinksDropped);
        return taken;
    }

    // How many of this save's changes write `format` (PendingChange::
    // formatsTouched()), set by the save loop before the first change. A
    // format's write session decides once, for the whole save, whether
    // the database goes behind a scratch copy, and the change that asks
    // first may be one that asks for none (a cue, hint 0) ahead of a bulk
    // write: the session takes this count as the least it plans for
    // (sharedFormatWriteSession()).
    void setChangesWriting(const std::string &format, int count) { m_changesWriting[format] = count; }
    int changesWriting(const std::string &format) const
    {
        const auto it = m_changesWriting.find(format);
        return it == m_changesWriting.end() ? 0 : it->second;
    }
    // Whether every change of this save that writes `format` is a playlist
    // edit that writes playlist tables alone (PendingChange::playlistEdited()
    // names one and writesRows() is false), set by the save
    // loop with the counts above. Such a save writes that database through
    // a scratch copy whatever its count (sharedFormatWriteSession()): a
    // playlist edit is a handful of rows each, every change costs the
    // stick its own commit and fsyncs, and one copy back is cheaper from
    // the first change on. For OneLibrary it is also what makes the copy
    // safe at all: only the playlist edits are known to reach
    // exportLibrary.db through sharedOneLibraryWriter() alone.
    void setPlaylistEditsOnly(const std::string &format, bool only) { m_playlistEditsOnly[format] = only; }
    bool playlistEditsOnly(const std::string &format) const
    {
        const auto it = m_playlistEditsOnly.find(format);
        return it != m_playlistEditsOnly.end() && it->second;
    }
    // The changes that write a playlist's order to every library: for each
    // playlist the last in the save that asks for it
    // (PendingChange::ordersPlaylist()), set by the save loop.
    void setPlaylistOrderers(QStringList changeIds) { m_playlistOrderers = std::move(changeIds); }
    bool ordersPlaylist(const QString &changeId) const { return m_playlistOrderers.contains(changeId); }
    const QStringList &summaryNotes() const { return m_summaryNotes; }
    // Informational, not something to act on (the unused cover rows a
    // Cover Art repair removed): `sentence` for the summary dialog when it
    // opens anyway, `clause` for a page's toast, which keeps a whole save
    // quiet ("3 tracks repaired, 2 unused cover rows removed").
    void addSummaryInfo(const QString &sentence, const QString &clause)
    {
        m_summaryInfo << sentence;
        m_summaryInfoClauses << clause;
    }
    const QStringList &summaryInfo() const { return m_summaryInfo; }
    const QStringList &summaryInfoClauses() const { return m_summaryInfoClauses; }
    bool rekordboxBaselineRecordedBySave() const { return m_baselineRecordedBySave; }

    // Writes a writer holds in memory past the change that made them: the
    // save's one export.pdb buffer, which every change that shares it
    // (PendingChange::sharesHeldWrites()) adds its rows to, so a save that
    // imports a thousand tracks reads, parses and writes the file once.
    // `land` writes what is held to the file and lets go of the buffer,
    // so the next change to ask reads the file again; it throws when the
    // file cannot be written. Registered once per writer.
    void onLandHeldWrites(std::function<void()> land);
    // Lands every held write, in the order registered; the first that
    // throws stops the rest and its exception is passed on. The save loop
    // calls it before every change that does not share them (whatever it
    // opens on its own then reads the file with every row in it) and once
    // after the last change, before anything reads the stick to finish the
    // save. Never after a failure: a save that goes back drops them, and
    // after rollBackSave() this is a no-op.
    //
    // A crash or a pulled stick mid-save therefore leaves export.pdb behind
    // the other libraries by every change whose rows were held since the
    // last landing, where a change that wrote the file itself left it
    // behind by that one change at most: the other libraries' rows of an
    // import or a playlist edit may be on the stick while export.pdb has
    // none of that stretch. The backup taken before the save, which Undo
    // Last Save restores, covers all of it alike.
    void landHeldWrites();

    void onFinish(std::function<void(bool ok)> hook);
    // As onFinish(), before any of those: what has to be on the stick
    // before a scratch copy is. One that throws fails the save, and
    // nothing is committed. onFinishLast(): after all of them.
    void onFinishFirst(std::function<void(bool ok)> hook) { m_finishFirstHooks.push_back(std::move(hook)); }
    void onFinishLast(std::function<void(bool ok)> hook) { m_finishLastHooks.push_back(std::move(hook)); }
    // After those too, whenever it was registered: what is written only once
    // every library is on the stick. saveFailed() says whether one is not.
    void onLibrariesCommitted(std::function<void(bool ok)> hook) { m_librariesCommittedHooks.push_back(std::move(hook)); }
    // Whether this save writes a scratch copy of `liveFile`.
    bool writesScratchCopyOf(const std::string &liveFile) const;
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

    std::vector<UndoableBackup> takeBackups();

    // The files this save touched, each as it last saw it; see
    // CarryOnStamps. Taken at the end of the save, after any rollback.
    CarryOnStamps carryOnStamps() const;
    // A file's stamp as carryOnStamps() takes it: none when its state
    // cannot be seen (its folder is gone, it cannot be read, or another
    // program holds it unreadable). Absent counts as seen only while the
    // folder it would be in is there.
    static std::optional<infrastructure::StickDatabaseStamp::File> stampForCarryOn(const std::string &path);

private:
    // For carryOnStamps(): normalizedPathKey -> the live file and its last
    // known stamp, none while unknown. A file goes in when it is
    // protected, unknown until its change ends (endChange() stamps it) or
    // the rollback puts it back (noteOwnPutBack()). The finish hooks'
    // commits write live files, so they make every file unknown again.
    struct CarryOnFile
    {
        std::string path;
        std::optional<infrastructure::StickDatabaseStamp::File> stamp;
    };
    std::map<std::string, CarryOnFile> m_carryOnFiles;
    std::set<std::string> m_carryOnUnstamped;  // keys, since the change began
    void trackForCarryOn(const std::string &liveFile);
    void restampForCarryOn(const std::string &key);
    std::optional<infrastructure::backup::StickSpace> m_spaceForTesting;
    StickWriteCosts m_writeCosts;
    WriteMeasurements m_measured;
    // The change running: its Engine edits, its time that was no edit
    // (noteChangeTimeNotEdit()), whether it wrote exportLibrary.db
    // directly. Reset by beginChange().
    std::optional<std::chrono::steady_clock::time_point> m_engineEditStart;
    double m_engineEditNotEditBefore = 0.0;
    double m_changeEngineSeconds = 0.0;
    int m_changeEngineEdits = 0;
    double m_changeNotEditSeconds = 0.0;
    bool m_changeOneLibraryDirect = false;
    bool m_changeWorkOfMany = false;
    std::uint64_t m_changeWaitsBefore = 0;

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
        // Progress units for the bar: one per
        // FilesystemBackupStore::CopyChunkBytes a file in byLabel holds,
        // rounded up and at least one, and one per file in absentByLabel, the same rule the store
        // ticks with (#345).
        std::uint64_t units() const;
        // The bar's units for noting every file before the first copy.
        std::uint64_t checkUnits() const;
        static std::uint64_t unitsOf(const std::vector<std::string> &files);
    };
    BackupPlan planBackup(const std::vector<BackupTarget> &targets) const;

    // A file as it was right before it was copied.
    struct Copied
    {
        std::string path;
        infrastructure::ContentStamp before;
        std::string whole;  // the hash of all it held then, if it was taken
    };

    // The undo copy startUndoCopyInBackground() began: per label, the
    // record it made, for the join.
    struct UndoCopyDone
    {
        std::string label;
        application::BackupRecord record;
        std::vector<std::string> files;
        std::vector<std::string> absent;
    };
    std::future<std::vector<UndoCopyDone>> m_undoCopy;
    // normalizedPathKey of every file that copy holds, until the join.
    std::set<std::string> m_undoCopyPending;
    // The ones of those a change asked a backup of meanwhile, each logged once.
    std::set<std::string> m_undoCopyAwaited;
    size_t m_undoCopyFiles = 0;
    // Set by a join that found the copy failed: what every later join throws.
    std::optional<std::string> m_undoCopyFailed;
    // It failed because the stick is full: the next join says so (#416).
    bool m_undoCopyFoundStickFull = false;
    [[noreturn]] void throwUndoCopyFailed() const;
    // What that copy was to hold, as it was when the copy began. Nothing of
    // it is written before the join, so one that differs at a retake was
    // changed by another program (#271).
    std::vector<BackupTarget> m_undoCopyTargets;
    std::vector<Copied> m_undoCopyBefore;
    // The copy met a file another program has open. It does not wait on its
    // own thread, where nobody would hear of it and Cancel would not end
    // it: the next joinUndoCopy() takes it again on the save's thread.
    bool m_undoCopyOwed = false;
    bool m_undoCopyRetaking = false;
    void retakeUndoCopy();
    // Whether `path` still holds what it did at `before`, which takes over
    // the time it has now where only that moved. `theirsAlready`: known to be
    // another program's, so once let go of its content is taken as it is.
    infrastructure::ContentStamp::Since sinceNoted(const std::string &path, infrastructure::ContentStamp &before,
                                                   const infrastructure::StickDatabaseStamp::File &now,
                                                   bool theirsAlready = false);
    // Whether `path`, stamped `before` and `now`, only has another time on
    // the same bytes: FAT rounds a time, and a program that closes a file
    // may set it. Told from the hash taken as the undo copy alongside began,
    // before any change read the file, or for a file too large for that from
    // a copy known to be from then. The copy a rollback puts back has to hold
    // the same. Only until the undo copy is there: after that the save writes
    // these files itself. False when there is no telling.
    bool onlyTimeMoved(const std::string &path, const infrastructure::StickDatabaseStamp::File &before,
                       const infrastructure::StickDatabaseStamp::File &now);
    // The store's repair notes while the copy runs, for the log at the join:
    // log() is not for two threads.
    std::mutex m_undoCopyNotesMutex;
    std::vector<std::string> m_undoCopyNotes;
    // The running copy's answer, without taking it again.
    void collectUndoCopy();
    // Joins without throwing, for the paths that report a failure already
    // (rollbacks, discards); the failure stays for the next join to throw,
    // and a copy to take again for the next to take.
    void joinUndoCopyQuietly() noexcept;

    application::CancellationToken m_cancel;
    application::ProgressReporter &m_progress;
    StatusSink m_status;
    QString m_rekordboxPath;
    QString m_enginePath;
    std::unique_ptr<application::OperationLog> m_log;
    std::unique_ptr<infrastructure::backup::FilesystemBackupStore> m_backupStore;
    std::map<std::string, std::string> m_backedUp;  // normalizedPathKey(file) -> backup id
    void lookAtLateBackup(const std::string &file);
    // The same for a file made in the middle of a save, whose name is not
    // known before, as an imported track's analysis: not copied, and so not
    // told, but it takes room.
    void lookAtNewFile(const std::string &file);
    std::optional<std::set<std::string>> m_counted;  // normalizedPathKey, see countedForRoom()
    std::vector<std::string> m_undeclared;
    std::uint64_t m_roomKept = 0;
    // The save's first "backed up" line is on the stick before the save
    // writes there: pulled halfway, the stick would else keep what was
    // written and an "in step" line from before it as the log's last (#457).
    void syncBackupLine();
    bool m_backupLineSynced = false;
    // label -> this save's record for it. Only ids backup() has just given
    // back: discardBackupsTakenThisSave() deletes what is named here.
    std::map<std::string, std::string> m_recordByLabel;
    void noteRecordFiles(const std::vector<std::string> &files);
    std::vector<std::string> m_recordFiles;
    std::set<std::string> m_recordFileKeys;
    mutable std::mutex m_writtenLock;
    std::map<std::string, WrittenFile> m_written;  // by normalizedPathKey
    std::unique_ptr<infrastructure::DurableWriteObserver> m_writeObserver;
    std::map<std::string, PutBackTime> m_putBackTimes;  // by normalizedPathKey
    bool m_keepWrittenTimes = false;
    UndoFingerprints m_checkBeforeWriting;          // by normalizedPathKey, taken out once compared
    std::set<std::string> m_changedBeforeWriting;
    std::set<std::string> m_unknownBeforeWriting;
    CutOffWrites m_cutOffWrites;  // under m_writtenLock
    std::set<std::string> m_mayBeWritten;  // by normalizedPathKey, under m_writtenLock
    // noteOnlyWhereFree(), by normalizedPathKey, under m_writtenLock, with the
    // size of each file this save wrote there; nullopt for one not known.
    std::map<std::string, std::vector<std::optional<std::uintmax_t>>> m_onlyWhereFree;
    // What isOwnFile() found by reading a file whole, for as long as its size
    // and time stay: asked more than once in a save. Under m_writtenLock.
    struct ReadWhole
    {
        std::uintmax_t size = 0;
        std::filesystem::file_time_type modified{};
        bool own = false;
    };
    mutable std::map<std::string, ReadWhole> m_readWhole;  // by normalizedPathKey
    std::map<std::string, std::string> m_leftInPlace;  // leftInPlace(): key -> path
    std::set<std::string> m_foundAnothers;  // noteFoundAnothers(), by normalizedPathKey
    void noteOnlyWhereFree(const std::vector<BackupTarget> &targets);
    // Whether the file at `path`, which is there, is one this save put there.
    // Always yes for a path not noted by noteOnlyWhereFree(). By size and
    // time: a program that keeps both as it writes is not seen. Where the
    // time moved, by its bytes: the same ones count as this save's, whoever
    // wrote them, as the song they were copied from has them. Throws when it
    // could not be read to tell.
    bool isOwnFile(const std::string &path) const;
    // Whether noteOnlyWhereFree() noted `path`.
    bool isOnlyWhereFree(const std::string &path) const;
    // Before every try of putBack()'s to remove `path`, which this save
    // created, if it is only where free or its library has a scratch copy:
    // of any other file this can't tell. Changed where another program did, or, with `anothers` set,
    // where a file in such a place is not this save's.
    infrastructure::MayReplace mayRemoveOwn(const std::string &path, bool &anothers);
    bool m_everyWriteIsTold = false;
    std::vector<UndoableBackup> m_backups;
    std::vector<std::string> m_spareOfThisClick;  // spareBackupsOfThisClick()
    UndoRefusal m_undoRefusal = UndoRefusal::None;
    UndoAsked m_undoAsk;
    bool m_wentOverAYes = false;
    std::vector<std::string> m_undoMayNeed;       // setBackupsUndoMayNeed()
    application::PathsAtOrUnder m_stagedNeed;     // setPlacesStagedChangesNeed()
    std::function<bool()> m_stickWentAway;        // setStickWentAway()
    std::function<bool()> m_stickWasPulled;       // setStickWasPulled()
    bool m_hadRoot = false;                       // the stick's own folder was there at the start
    bool m_wentBeforeTheEnd = false;              // stickWentBeforeTheEnd()
    std::function<std::optional<QString>(const QString &)> m_stickIdentityLookup;
    std::function<bool()> m_unitBegun;
    // Engine databases this save may write in place. Noted when the save
    // is gone (declared before m_wholeSaveShared and m_shared, so after
    // every writer closed and any roll back), whether it succeeded or not.
    struct EngineDbNotes {
        std::set<std::string> paths;
        ~EngineDbNotes();
    };
    EngineDbNotes m_engineDbNotes;
    void noteEngineDbWrite(const std::string &file);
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
    std::vector<std::function<void(bool)>> m_finishFirstHooks;
    std::vector<std::function<void(bool)>> m_finishLastHooks;
    std::vector<std::function<void(bool)>> m_librariesCommittedHooks;
    std::vector<std::function<void()>> m_landHeldWrites;
    bool m_hooksRan = false;
    std::vector<std::function<void(const AfterCommit &)>> m_afterCommitHooks;
    bool m_afterCommitRan = false;
    TagsReader m_tagsReader;
    bool m_baselineRecordedBySave = false;
    bool m_recordInStep = false;
    bool m_undoneWithTheSaveBefore = false;
    QStringList m_summaryNotes;
    QStringList m_playlistOrderers;
    QStringList m_oneLibraryWrittenUnchecked;
    QStringList m_oneLibraryBankLinksDropped;
    QStringList m_summaryInfo;
    QStringList m_summaryInfoClauses;
    std::map<std::string, int> m_changesWriting;
    std::map<std::string, bool> m_playlistEditsOnly;

    // Whether this save has a stick to log to; tests run without one.
    bool hasStick() const { return !m_rekordboxPath.isEmpty() || !m_enginePath.isEmpty(); }

    struct Checkpoint
    {
        std::string original;
        std::string copy; // empty when the file did not exist, or `damaged`
        // The copy is the file as it was before the save, and the save's
        // own (m_saveCheckpoints holds it too, in m_saveCheckpointDir): a
        // change that drops this checkpoint must not delete the copy.
        bool keptForSave = false;
        // The file was there and could not be copied: damaged on the stick
        // (protectForUndo()).
        bool damaged = false;
        // The copy holds the file as it was when the undo copy alongside
        // began (m_undoCopyBefore), as its stamp says right before and right
        // after it was taken: not one another program changed in between.
        bool asUndoCopyBegan = false;
        // Of all the copy holds, once asked for; empty when it did not read.
        std::optional<std::string> copyHash;
        // The file's time when the copy was taken, before this save wrote it.
        std::optional<std::filesystem::file_time_type> before;
        // A library's own file: as it was right before it was copied, and
        // whether every write from then on moves its time.
        std::optional<infrastructure::StickDatabaseStamp::File> asCopied;
        bool timeTold = false;
    };
    // Another program has it to itself, so its bytes can't be compared, but
    // this save never wrote it: there is nothing to put back.
    bool heldAndNeverWritten(const Checkpoint &checkpoint) const;
    bool toldToBeWritten(const std::string &path) const;  // noteMayBeWritten()
    // A file put back (or found back already): PutBackTime.
    void notePutBackTime(const Checkpoint &checkpoint);
    // Puts every checkpoint in `checkpoints` back, newest first, the
    // cue-origins files after all others, and a database before its -wal
    // and -journal (#418): copies over, files that did not
    // exist removed. Fills `notPutBack` with the
    // ones that did not go back and counts in `putBack` the ones that did;
    // returns the first error.
    std::optional<QString> putBack(const std::vector<Checkpoint> &checkpoints, std::set<std::string> &notPutBack,
                                   int &putBack);
    // Writes `copy` over `original`, a log beside a database settled into it
    // first (settle_for_put_back.hpp). Throws when it could not.
    void putCopyBack(const std::string &copy, const std::string &original);
    // A file a change of this save moved (noteMoved()), to move back.
    struct Move
    {
        std::string from;
        std::string to;
        std::uintmax_t sizeBytes = 0;
        // The change, and the save, had a checkpoint of either name before
        // this move: it is undone before that checkpoint goes back.
        bool afterChangeCheckpoint = false;
        bool afterSaveCheckpoint = false;
        bool setAside = false;  // by setAside()
    };
    Move moveOf(const std::string &from, const std::string &to, std::uintmax_t sizeBytes) const;
    // Undoes `moves` and puts `checkpoints` back, newest first where the two
    // name the same file: a move after its file's checkpoint first, then the
    // checkpoints, then the other moves. Over a file whose move could not be
    // undone no checkpoint is written: it may be the only one of its bytes.
    // Leaves in `moves` what did not go back.
    std::optional<QString> putBackWithMoves(const std::vector<Checkpoint> &checkpoints, std::vector<Move> &moves,
                                            bool Move::*afterCheckpoint, std::set<std::string> &notPutBack,
                                            int &putBackCount);
    // Moves each file in `moves` back, newest first, and leaves in the list
    // the ones that did not go back; counts in `putBack` the ones that did
    // and returns the first error. A file still at `from` and not at `to`
    // was never moved; a file at `to` of another size is not the one moved
    // there, and is left where it is, as an error.
    std::optional<QString> putBackMoves(std::vector<Move> &moves, int &putBack);
    // The -shm indexes a -wal that was just replaced; SQLite rebuilds it.
    void removeSharedMemoryFiles(const std::vector<Checkpoint> &checkpoints);
    std::vector<Move> m_movesThisChange;
    std::vector<Move> m_movesThisSave;
    // A database with only part of its set put back has one generation's
    // .db beside another's sidecars, which SQLite would replay into it on
    // the next open: its sidecars are renamed out of reach. Not where the
    // database itself could not go back (m_leftWhole): its sidecars were
    // left alone then, and are its own. True when it was one of those.
    bool setAsideMixedSidecars(const std::string &dbPath, const std::set<std::string> &notPutBack);
    // The databases this save protected: the .db of each of its checkpoints.
    std::set<std::string> databasesOfSave() const;
    // Closes the writers (`wholeSave`: closeWriters(), else the change's,
    // m_shared) so that none checkpoints its log into a database another
    // program changed while the save waited (#514): exportLibrary.db's
    // writer by leaveLogAloneOf(), m.db's by a SqliteHoldShared kept open
    // until they are closed. Returns those databases. One it could not keep
    // out is in logsNotKeptOut().
    std::vector<std::string> closeWritersBesideOthers(bool wholeSave);
    // After a close by closeWritersBesideOthers() and whatever put back or
    // moved logs since: which of `databases` still has a change log beside
    // it that is to be said. `goingBack`: the save's frames in it are of
    // a change that went back, also where the other program wrote the log.
    void noteLogsLeftBesideOthers(const std::vector<std::string> &databases, bool goingBack);
    std::map<std::string, std::pair<std::string, std::function<bool()>>> m_logKeepers;  // key -> db, leave
    std::set<std::string> m_wroteBesideOthers;                // key: its writer had written as it was left alone
    std::map<std::string, std::string> m_logsNotKeptOut;       // key -> its database
    std::map<std::string, std::string> m_logsLeftBesideOthers; // key -> its database
    std::map<std::string, std::string> m_sharedLogsBesideOthers;  // key -> its database
    // With `damaged`, a file that is damaged on the stick is added to it
    // rather than refused.
    void protectFiles(const std::vector<std::string> &files, std::vector<std::string> *damaged = nullptr);
    void protectFile(const std::string &file, std::vector<std::string> *damaged);
    // The files copied (into the undo record, or aside for a rollback) that
    // the save has not yet been cleared to write, as they were just before:
    // after a wait for an open file every one must still be like that, or
    // the copies show two states of the stick (#271).
    std::map<std::string, Copied> m_copied;  // normalizedPathKey
    std::uint64_t m_waitsSeen = infrastructure::openFileWaits();
    void noteBeforeCopying(const std::string &file);
    // backupAllNow()'s two looks at a file it copies: its size and time
    // before the first copy, its head just before its own.
    void noteSizeAndTimeBeforeCopying(const std::string &file);
    void noteHeadBeforeCopying(const std::string &file);
    // Throws when one of them changed. Looks only after a wait.
    void stopIfCopiedFilesChanged();
    // A scratch copy (a redirectWrites() target) or one of its sidecars.
    bool isScratchCopy(const std::string &file) const;
    bool m_saveFailed = false;
    // From before the save's first backup, for its stick alone.
    std::optional<infrastructure::DeviceWriteErrorWatch> m_stickWrites;
    std::set<std::string> m_changedByOthers;  // normalizedPathKey, this save
    // The databases of those of which that is not proven: another program had
    // it to itself, and it is not known to be as before (#543).
    std::set<std::string> m_onlyMayHaveChanged;
    // Whether what `path` holds now is as before this save or a write of its
    // own: by the save's copy from before its first write, the hashes of what
    // it wrote, and its log. None where none of these is there.
    infrastructure::ContentStamp::Known knownContent(const std::string &path);
    // An m.db with a log of the save's beside it that a wait found held:
    // another program has it, and what it holds can't be told (#543). Held
    // as the writers close where it is not as before the save, as one
    // changed by others is; not taken for changed.
    std::set<std::string> m_heldBesideOurLog;  // normalizedPathKey, this save
    // A database whose scratch copy is not committed yet, as it was when
    // that was made.
    struct ScratchSource
    {
        infrastructure::StickDatabaseStamp before;
        std::string hash;  // of all it held
        // The same three files, for while their times may hide a write (#492).
        infrastructure::ContentStamp db;
        infrastructure::ContentStamp wal;
        infrastructure::ContentStamp journal;
    };
    std::map<std::string, ScratchSource> m_scratchSources;  // normalizedPathKey
    // Whether the database `path` belongs to may be replaced. Yes when it
    // has no scratch copy; one found changed is noted in m_changedByOthers.
    // NotNow when one of its files cannot be looked at (m_notLookedAt).
    infrastructure::MayReplace mayReplace(const std::string &path);
    std::string m_notLookedAt;
    // mayReplace() for a database with a scratch copy, none for any other
    // file: its replace then leaves it when its size or time moved.
    std::function<infrastructure::MayReplace()> replaceGuard(const std::string &path);
    // The rollback wrote `path` from the local copy `from`, or removed it
    // (`from` empty), which is no other program's change.
    void noteOwnPutBack(const std::string &path, const std::string &from);
    WaitWatch *m_waitWatch = nullptr;
    // The save's copy of a file from before its first write, by
    // normalizedPathKey(), and its SHA-256 (empty when it did not read).
    Checkpoint *saveCopyOf(const std::string &key);
    static const std::string &hashOfCopy(Checkpoint &checkpoint);
    // Logs beside a database another program wrote that are of the one from
    // before: it held the database with no sharing, wrote it, and the log
    // stayed as it was. By whichever way that was found out, they come here,
    // and setAsideMixedSidecars() moves them out of SQLite's reach (#492).
    std::map<std::string, infrastructure::ContentStamp> m_olderLogs;  // normalizedPathKey
    std::map<std::string, std::string> m_olderLogsStayed;             // key -> its database
    std::set<std::string> m_maybeOlderLogs;                           // normalizedPathKey: may be theirs
    std::map<std::string, std::string> m_maybeOlderLogsStayed;        // key -> its database
    // olderLogsBeside() and maybeOlderLogsBeside(): the databases of
    // `stayed`, each once, not in `besides`. `sure`: the logs of
    // m_olderLogsStayed, else those of m_maybeOlderLogsStayed.
    std::vector<std::string> logsStayedBeside(const std::map<std::string, std::string> &stayed,
                                              const std::set<std::string> &besides, bool sure) const;
    bool m_putBackHeldOpen = false;
    // Whether a library folder is there. Not the stick's root: a mount
    // point can stay behind, empty.
    bool stickIsThere() const;
    // A save that started without a library folder cannot tell.
    bool m_hadLibrary = false;
    bool stickWent() const { return m_hadLibrary && !stickIsThere(); }
    // WaitWatch::settle() of the save's own, if there is one, and the stick
    // did not go: also outside a wait.
    bool settled() { return (!m_waitWatch || m_waitWatch->settle()) && !stickWent(); }
    // What the rollback leaves to another program: key -> path.
    std::map<std::string, std::string> m_leftToOthers;
    QString leftToOthers() const;
    // `error`, with the files left to another program, if any.
    std::optional<QString> withLeftToOthers(const std::optional<QString> &error) const;
    QString m_onlyLeftToOthers;
    QString m_notPutBack;
    // The files given their content back since the last change ended, by
    // its rollback or by the save's after it: normalizedPathKey.
    std::set<std::string> m_restored;
    // What putBack() puts back, while it runs: a database that holds that is
    // as this rollback has it, also where the save's own copy is older (#543).
    const std::vector<Checkpoint> *m_goingBack = nullptr;
    // The databases the last putBack() could not put back and left on the
    // stick with their own -wal and -journal: normalizedPathKey.
    std::set<std::string> m_leftWhole;
    std::vector<std::string> m_undoRecords;
    bool m_undoesUnfinishedSave = false;
    // The note's records when this save first wrote it.
    std::optional<infrastructure::backup::InterruptedSaveNote> m_noteBefore;
    bool m_noteStands = false;
    std::error_code m_noteFailure;  // why the last note was not written
    bool m_noteMissing = false;  // the stick does not name every record of this save
    bool m_undoRecordsReleased = false;
    bool m_withoutUndoCopy = false;
    bool m_removedWithoutUndoCopy = false;
    bool m_replacedUnreadableNote = false;
    // The .seabass-stale files setAsideMixedSidecars() made in this save,
    // removed again once rollBackSave() has put everything back.
    std::vector<std::string> m_setAsideThisSave;
    std::optional<infrastructure::ScratchDirGuard> m_saveCheckpointDir;
    std::vector<Checkpoint> m_saveCheckpoints;
    std::set<std::string> m_saveProtected;  // normalizedPathKey, this save
    bool m_inChange = false;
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
    std::vector<std::function<void(bool)>> m_thisChangeEndHooks;
    void runThisChangeEnd(bool done);
};

}  // namespace seabass::gui
