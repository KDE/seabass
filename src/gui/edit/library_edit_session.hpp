// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QFutureWatcher>
#include <QObject>
#include <QQmlEngine>
#include <QString>
#include <QStringList>
#include <QVariantMap>

#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <atomic>
#include <memory>
#include <vector>

#include "application/path_key.hpp"
#include "application/ports/cancellation_token.hpp"
#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/backup/stick_write_lock.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/undo_tracking.hpp"

namespace seabass::gui
{

class EditSessionRegistry;

// One library's edit state in this instance (see docs/edit-mode-and-
// cancel.md): the staged changes, the edit lock, and the save that writes
// them. Owned by EditSessionRegistry, keyed by library id; pages and
// controllers look it up, never create one.
//
//   state: "idle"    -- open, nothing staged
//          "editing" -- changes staged (the edit lock is held from the
//                       first one on; see lockHeld)
//          "writing" -- a save is running
//
// The lock is taken at the first staged change and kept until the session
// is clean *and* no page holds it open any more (a page keeps its session
// open for its lifetime), or until discard(). GUI thread only; the save
// loop runs on a worker with copies of the changes.
class LibraryEditSession : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("Obtained from EditSessionRegistry")
    Q_PROPERTY(QString libraryId READ libraryId CONSTANT)
    Q_PROPERTY(QString stickLabel READ stickLabel NOTIFY stickLabelChanged)
    Q_PROPERTY(QString state READ state NOTIFY stateChanged)
    Q_PROPERTY(bool dirty READ dirty NOTIFY pendingChanged)
    // The page that owns the staged batch, "" when nothing is staged. No
    // other page may stage into this library until it is clean again.
    Q_PROPERTY(QString editorOwner READ editorOwner NOTIFY pendingChanged)
    // Every page with changes staged, in order: Free Up Space's beside
    // another page's (#471), each saved and discarded as a part of its own.
    Q_PROPERTY(QStringList stagedOwners READ stagedOwners NOTIFY pendingChanged)
    Q_PROPERTY(bool writing READ writing NOTIFY stateChanged)
    // The save running now was started by saveInBackground(): the page
    // that started it shows its progress itself, and the modal write
    // dialog stays closed. Set before writing turns true, cleared on the
    // same stateChanged that turns it false.
    Q_PROPERTY(bool writingPassively READ writingPassively NOTIFY stateChanged)
    // What the page that saves in the background says it is saving
    // ("dedup": Clean Up Duplicates), taken when the save starts. The window
    // reports such a save when it ends, whether or not the page is still
    // there (#387), and says what it is while the window is closed on it.
    Q_PROPERTY(QString backgroundTag READ backgroundTag WRITE setBackgroundTag)
    Q_PROPERTY(bool lockHeld READ lockHeld NOTIFY stateChanged)
    // A Save pressed that runs later, and the part it was pressed for.
    Q_PROPERTY(bool saveOwed READ saveOwed NOTIFY stateChanged)
    Q_PROPERTY(QString owedPart READ owedPart NOTIFY stateChanged)
    Q_PROPERTY(int pendingCount READ pendingCount NOTIFY pendingChanged)
    Q_PROPERTY(QStringList pendingDescriptions READ pendingDescriptions NOTIFY pendingChanged)
    // How many playlists the staged changes edit, when every one of them
    // is a playlist edit (PendingChange::playlistEdited); 0 as soon as one
    // is anything else. The Save button names playlists by it.
    Q_PROPERTY(int playlistsEdited READ playlistsEdited NOTIFY pendingChanged)
    Q_PROPERTY(QString writeLabel READ writeLabel NOTIFY writeProgressChanged)
    // In place of the save's "do not remove your USB stick": what the save
    // waits for while another program has a library file open (#271).
    Q_PROPERTY(QString writeNotice READ writeNotice NOTIFY writeProgressChanged)
    // That wait is the rollback's: there is nothing left to cancel, and
    // the window may be closed.
    Q_PROPERTY(bool waitingToPutBack READ waitingToPutBack NOTIFY writeProgressChanged)
    // The save is past its wait for the stick's background reads and
    // writes: a pull now cuts it off (#371).
    Q_PROPERTY(bool writeStarted READ writeStarted NOTIFY writeProgressChanged)
    Q_PROPERTY(int writeCurrent READ writeCurrent NOTIFY writeProgressChanged)
    Q_PROPERTY(int writeTotal READ writeTotal NOTIFY writeProgressChanged)
    Q_PROPERTY(bool cancelRequested READ cancelRequested NOTIFY writeProgressChanged)
    // How many tracks the running save deletes in one go: a cancel keeps
    // all of them or none, and the dialog says so.
    Q_PROPERTY(int deletesTogether READ deletesTogether NOTIFY writeProgressChanged)
    Q_PROPERTY(bool canUndo READ canUndo NOTIFY canUndoChanged)
    // The last save to this stick never finished (pulled mid-save, or
    // Seabass stopped): Undo Last Save puts back what it had written.
    Q_PROPERTY(bool interruptedSave READ interruptedSave NOTIFY canUndoChanged)
    // Save first puts back what that interrupted save wrote, from its
    // backups, checks the stick, and only then saves what is staged
    // (#232): a page asks before it, and says so. Only for a save of this
    // session cut off on a stick known by a strong id (m_cutOff): one
    // adopted from the stick's note is offered as Undo, never carried on.
    Q_PROPERTY(bool saveFinishesInterruptedFirst READ saveFinishesInterruptedFirst NOTIFY canUndoChanged)
    // The files the cut-off save touched whose state Seabass could not see
    // when it stopped (names only): the page's question names them, since
    // Carry On cannot tell whether something else wrote them since.
    Q_PROPERTY(QStringList carryOnUnknownFiles READ carryOnUnknownFiles NOTIFY canUndoChanged)
    Q_PROPERTY(bool stickPresent READ stickPresent NOTIFY stickPresenceChanged)
    Q_PROPERTY(QString stickIdentityStrength READ stickIdentityStrength NOTIFY stickPresenceChanged)
    // {written, total, unit, cancelled, error} of the last save.
    Q_PROPERTY(QVariantMap lastSummary READ lastSummary NOTIFY saveFinished)
    // Whether the stick may be too full for a save's backup, measured once
    // when the session opens. See infrastructure/backup/stick_space.hpp.
    // NOTIFY, not CONSTANT: the measurement behind these runs on a worker
    // thread now (it is thousands of stats on a real stick) and lands
    // after the page is already up, so a binding has to be told.
    Q_PROPERTY(bool backupMayNotFit READ backupMayNotFit NOTIFY stickSpaceChanged)
    // Whether that measurement has come in: until then backupMayNotFit says
    // what an earlier one found, or false because nothing is known yet.
    Q_PROPERTY(bool stickSpaceMeasured READ stickSpaceMeasured NOTIFY stickSpaceChanged)
    Q_PROPERTY(double stickBytesFree READ stickBytesFree NOTIFY stickSpaceChanged)
    Q_PROPERTY(double stickBytesCapacity READ stickBytesCapacity NOTIFY stickSpaceChanged)
    Q_PROPERTY(double backupBytesWorstCase READ backupBytesWorstCase NOTIFY stickSpaceChanged)
    // What is staged would be saved without an undo copy, as the last
    // lookAtRoomForUndoCopy() found it: the page says so before Save (#471).
    // False while nothing is known.
    Q_PROPERTY(bool undoCopyLeftOut READ undoCopyLeftOut NOTIFY undoCopyLeftOutChanged)

public:
    LibraryEditSession(EditSessionRegistry *registry, QString libraryId, QString stickLabel, QString mountPoint,
                       QObject *parent = nullptr);
    ~LibraryEditSession() override;

    QString libraryId() const { return m_libraryId; }
    QString stickLabel() const { return m_stickLabel; }
    QString mountPoint() const { return m_mountPoint; }
    QString state() const;
    bool dirty() const { return !m_changes.empty(); }
    QString editorOwner() const { return m_editorOwner; }
    QStringList stagedOwners() const;
    // Whether a staged change of a page other than Free Up Space reads
    // `place` on the stick, or something under it, when it is saved
    // (PendingChange::stickPlacesNeeded, sourcePaths): Free Up Space's row
    // for it cannot be ticked (#471).
    Q_INVOKABLE bool stagedChangeNeeds(const QString &place) const;
    // How many of the staged changes the page `owner` saves or discards,
    // and what they are: its part, Free Up Space's or the other page's
    // (#471), none when only the other part is staged.
    Q_INVOKABLE int pendingCountOf(const QString &owner) const;
    Q_INVOKABLE QStringList pendingDescriptionsOf(const QString &owner) const;
    bool writing() const { return m_writing; }
    bool writingPassively() const { return m_writingPassively; }
    QString backgroundTag() const { return m_backgroundTag; }
    // For the next saveInBackground() only, which takes it (#371): set at
    // the press of Save, never left on the session for a later save.
    void setBackgroundTag(const QString &tag) { m_backgroundTag = tag; }
    // The tag the running background save was started with, "" when none runs.
    QString runningBackgroundTag() const { return m_writingPassively ? m_savingTag : QString(); }
    // The stick's strong id (EditSessionRegistry::strongStickIdentityAt) when
    // the background save started, "" when it has none: what a button that
    // opens a page of "that stick" afterwards compares, not where it is
    // mounted nor a label that a look-alike shares.
    QString runningBackgroundStrongId() const { return m_writingPassively ? m_savingStrongId : QString(); }
    Q_PROPERTY(QString backgroundSaveTag READ runningBackgroundTag NOTIFY stateChanged)
    // "USB Stick X", or "the stick" when it has no label.
    QString stickName() const;
    // Why a stage() or stageAll() is refused while a save runs: the text
    // writeRefused() carries.
    QString writeRefusalText() const;
    bool lockHeld() const { return m_lockHeld; }
    int pendingCount() const { return static_cast<int>(m_changes.size()); }
    // What those changes carry, in the unit the summary names: a save of
    // 173 stray-cue changes writes 185 cues, and a bar or a refusal that
    // counts changes contradicts the sentence that follows it. See
    // PendingChange::unitsWritten().
    int pendingUnits() const
    {
        int units = 0;
        for (const auto &change : m_changes) {
            units += change->unitsWritten();
        }
        return units;
    }
    QStringList pendingDescriptions() const;
    // The staged changes' ids, in the order Save applies them.
    QStringList pendingIds() const;
    // What is staged, in save order, to read and not to change.
    const std::vector<std::shared_ptr<PendingChange>> &pendingChanges() const { return m_changes; }
    int playlistsEdited() const;
    QString writeLabel() const { return m_writeLabel; }
    QString writeNotice() const { return m_writeNotice; }
    bool waitingToPutBack() const { return m_waitingToPutBack; }
    // The save running now waited while the stick was away, and the same
    // stick (verified by its hardware or filesystem identity) is back
    // where it was: the save carries on by itself (#229), so the "stick
    // removed" notice has nothing left to ask.
    bool carriesOnAfterReturn() const;
    int writeCurrent() const { return m_writeCurrent; }
    int writeTotal() const { return m_writeTotal; }
    bool cancelRequested() const { return m_cancelRequested; }
    int deletesTogether() const { return m_deletesTogether; }
    bool canUndo() const { return !m_lastBackups.empty(); }
    // The backup records Undo Last Save would restore, by id: what a
    // prune of old backups must leave on the stick.
    QStringList lastSaveBackupIds() const
    {
        QStringList ids;
        for (const auto &backup : m_lastBackups) {
            ids << backup.id;
        }
        return ids;
    }
    // What Undo Last Save would restore: the registry keeps it when it
    // drops this session (EditSessionRegistry::closeSession).
    const std::vector<UndoableBackup> &lastSaveBackups() const { return m_lastBackups; }
    // See m_undoFingerprints.
    const UndoFingerprints &lastSaveFingerprints() const { return m_undoFingerprints; }
    bool interruptedSave() const { return m_interruptedSave; }
    bool saveFinishesInterruptedFirst() const;
    QStringList carryOnUnknownFiles() const;
    // The user said yes to Carry On: the next save() may put back what the
    // cut-off save wrote. Without it save() refuses while
    // saveFinishesInterruptedFirst() holds, whoever calls it (Save All on
    // quit, a background save, the sync baseline), so nothing is put back
    // that the user was not asked about. One save() uses it up.
    // After the undo asked about files it cannot match (#413): yes puts
    // them back with the rest; no leaves everything as it is.
    Q_INVOKABLE void undoLastSaveOverAsked();
    Q_INVOKABLE void declineUndoQuestion();
    Q_INVOKABLE void confirmCarryOn();
    // For tests: the time limit of the checks before a carry on, and the
    // check of the stick itself (nullptr for the real one).
    static void setCarryOnCheckLimitForTesting(int milliseconds);
    using CarryOnCheck = std::function<std::vector<std::string>(const std::string &, const std::string &)>;
    static void setCarryOnCheckForTesting(CarryOnCheck check);
    // The save running now is past its wait for the stick's background
    // reads, and writes (#371): a pull now cuts it off rather than making
    // it wait for the stick (#229).
    bool writeStarted() const { return m_writing && m_waitOver && m_waitOver->load(); }
    // Test seam: called on the comparing worker once it has read the
    // stick's note, before it looks at the files.
    static void setCarryOnNoteReadForTesting(std::function<void()> hook);
    bool stickPresent() const { return m_stickPresent; }
    QString stickIdentityStrength() const { return m_stickIdentityStrength; }
    // The returned stick is known to be the very one that was pulled: its
    // serial, its filesystem id, or (an opened folder) its path matched. A
    // label and size match alone is not: another stick can share those.
    bool stickIdentityVerified() const
    {
        return m_stickIdentityStrength == QLatin1String("hardware")
            || m_stickIdentityStrength == QLatin1String("filesystem")
            || m_stickIdentityStrength == QLatin1String("folder");
    }
    QVariantMap lastSummary() const { return m_lastSummary; }

    // The catalog paths a save writes through. Set by whichever
    // controller stages first (they all know them); a later call with a
    // non-empty path fills in what is still unknown.
    void setLibraryPaths(const QString &rekordboxPath, const QString &enginePath);
    void setStickLabel(const QString &label);
    bool backupMayNotFit() const { return m_stickSpace.backupMayNotFit(); }
    bool stickSpaceMeasured() const { return m_stickSpaceMeasured; }
    bool undoCopyLeftOut() const { return m_undoCopyLeftOut; }
    // Looks, on a worker, by the reckoning the save goes by
    // (wouldLeaveOutUndoCopy()); undoCopyLeftOutChanged() after every look.
    Q_INVOKABLE void lookAtRoomForUndoCopy();
    // Test seam: what measures a stick's space when a session opens, in
    // place of infrastructure::backup::measureStickSpace; empty restores
    // it. The QML suite's scratch sticks live on the developer's own disk,
    // and a nearly full one opened the low-space dialog over every page
    // under test, swallowing their clicks.
    using StickSpaceMeasure = std::function<infrastructure::backup::StickSpace(const std::filesystem::path &)>;
    static void setStickSpaceMeasureForTesting(StickSpaceMeasure measure);
    // Test seam: called on the save's worker as it follows up the catalog
    // cache after the changes landed, once its claims are taken
    // (ClaimsTaken, the reads still held off) and once it has let the
    // stick's background reads go, before the refreshes start (ReadsLeft).
    // A test holds the worker there, or throws to take the follow-up's
    // failure path. Also called on the session's thread as onSaveFinished()
    // takes the result, before it tells the cache anything (SaveFinished;
    // not to throw from), so a test can look at what the worker alone left.
    // Set and cleared while no save runs; empty by default.
    enum class FollowUpPoint { ClaimsTaken, ReadsLeft, SaveFinished };
    static void setFollowUpHookForTesting(std::function<void(FollowUpPoint)> hook);
    // double, not qint64: QML numbers are doubles anyway, and a stick's
    // byte counts are far inside the 2^53 a double holds exactly.
    double stickBytesFree() const { return static_cast<double>(m_stickSpace.freeBytes); }
    double stickBytesCapacity() const { return static_cast<double>(m_stickSpace.capacityBytes); }
    double backupBytesWorstCase() const { return static_cast<double>(m_stickSpace.worstCaseBackupBytes); }

    // True when this session's library is a stick backup being browsed --
    // read-only by construction. Asked of the paths on disk, so it is
    // still right when the stick list has no row for the library (or has
    // a stale one); the registry consults it for exactly that reason.
    bool editsBrowsedBackup() const;

    // The stick's backups folder, from the catalog paths once known, else
    // from the mount point; empty when neither is.
    std::string stickRootString() const;
    std::string stickBackupDir() const;

    QString rekordboxPath() const { return m_rekordboxPath; }
    QString enginePath() const { return m_enginePath; }

    // Stages one change. The first one acquires the edit lock; a refusal
    // (another instance holds it) emits lockRefused(holder), stages
    // nothing and returns false. Re-staging an id replaces the old change,
    // in its place or last (PendingChange::restagedGoesLast).
    // A refusal while a save writes emits writeRefused() only when
    // announceRefusal: an edit the user just asked for is said in a
    // dialog, one staged in the background (a prepare that finished, a
    // setting reconciled) is not, and its caller says it in its own place.
    bool stage(std::unique_ptr<PendingChange> change, bool announceRefusal = true);
    // Stages again, from a fresh read, an edit the last save left alone
    // because the stick had changed (#425): the page's doing, not the
    // user's, so a refusal is quiet. Until the user stages that id again,
    // Undo Last Save may drop it: it is a leftover of the save undone.
    bool stageAgain(std::unique_ptr<PendingChange> change);
    // Many at once, all or none, with one pendingChanged() at the end. Each
    // goes where stage() would put it, and what has to follow one of them
    // (a delete of its playlist) goes behind the whole batch.
    // Staging a thousand one at a time is quadratic twice over -- each
    // stage() scans the list for a duplicate id, and each signal makes
    // QML rebuild the whole pending-description list for the Save
    // button's tooltip -- which froze the window on one button press.
    bool stageAll(std::vector<std::unique_ptr<PendingChange>> changes, bool announceRefusal = true);
    // The same for changes a caller made as shared ones (a batch built
    // and inspected before it is staged: stageTrackImport).
    bool stageAll(std::vector<std::shared_ptr<PendingChange>> changes, bool announceRefusal = true);
    // Whether `owner` may stage now, with everything stageAll() would take or
    // say for it: the stick's edit lock, or the refusal. For a page whose
    // tick is the staging: asked before the tick moves.
    bool prepareToStage(const QString &owner, bool announceRefusal = true);
    // `changes` in place of everything `owner` has staged, all or none, with
    // one pendingChanged(). An empty list takes the owner's out.
    bool replaceAll(const QString &owner, std::vector<std::unique_ptr<PendingChange>> changes);
    Q_INVOKABLE void unstage(const QString &changeId);
    // Same, for taking a batch back out again.
    void unstageAll(const QStringList &changeIds);
    bool hasChange(const QString &changeId) const;
    // The ids the last save reached and found nothing to do for
    // (ChangeOutcome::skip): changeApplied() is emitted for them too, as
    // they are off the pending list, so a page that shows what was
    // written asks this first.
    QStringList lastSkippedIds() const { return m_lastSkippedIds; }
    // Of those, the ones not written because the stick held something else
    // than they were chosen on (LeftAloneReason::ChangedSinceStaged): the
    // page can offer them again from a fresh read.
    QStringList lastChangedSinceStagedIds() const { return m_lastChangedSinceStagedIds; }
    // Of those, the ones whose change found what it was for there already
    // (PendingChange::foundDone): a page saying what the save did tells
    // them apart from the skips (#410: "Already in ..., nothing added").
    QStringList lastFoundDoneIds() const { return m_lastFoundDoneIds; }
    // The found-done ones that put an order in step on the way
    // (PendingChange::onlyReordered); not in lastFoundDoneIds.
    QStringList lastReorderedIds() const { return m_lastReorderedIds; }

    // `part` is the page whose Save it is (#471): with Free Up Space's
    // changes staged beside another page's, only that page's part is
    // saved, the other staying staged; nothing when that page has none.
    // "" saves everything staged. The part goes with the call, so what
    // starts it later (the Save a handler took, Carry On, its refusal and
    // summary) is for the same part.
    Q_INVOKABLE void save(const QString &part = QString());
    // The same save, for a page that shows the progress itself (an
    // import copying its tracks): writingPassively is true for as long
    // as writing is, and the user can carry on elsewhere meanwhile.
    Q_INVOKABLE void saveInBackground(const QString &part = QString());
    // The stick's write lock, taken already by a caller that wrote to the
    // stick before this save and must let nobody in between (an import
    // that copied its files ahead): the next save takes these instead of
    // taking its own, which it could not, the lock being one a second
    // open of it cannot share. The session lets go of them when that save
    // has ended, as saveFinished is told, or when it did not start.
    using HeldStickLocks = std::shared_ptr<std::vector<std::unique_ptr<infrastructure::backup::StickWriteLock>>>;
    void setHeldStickLocks(HeldStickLocks locks)
    {
        m_heldStickLocks = std::move(locks);
    }
    // Takes the place of save() (and of saveInBackground()) while set: a
    // caller that holds the stick's write lock for a save of its own that
    // is on its way (an import that copied its files ahead) answers a
    // Save pressed meanwhile, which could not take the lock. Unset (null)
    // by that caller before it starts its own save.
    void setSaveHandledBy(std::function<void()> handler)
    {
        m_saveHandledBy = std::move(handler);
    }
    // A Save that the handler above took and that has not run yet: the
    // window's Save on quit waits for it. Set by save() when the handler
    // takes it; ends when a save of this session starts writing or is
    // refused, or when the handler's caller says it will not save
    // (setSaveOwed(false, why), why saying so on screen). Also when Free Up
    // Space's part changes meanwhile (owedSaveTakenBack()).
    bool saveOwed() const { return m_saveOwed; }
    // The part the owed Save was pressed for, "" for everything (two
    // pages' Saves pressed, or one that named none): the handler's caller
    // names it when it runs that Save. A save() naming no part is never
    // taken for it.
    QString owedPart() const { return m_saveOwed ? m_owedPart : QString(); }
    QString owedSaveDropped() const { return m_owedSaveDropped; }
    void setSaveOwed(bool owed, const QString &droppedBecause = QString());
    Q_INVOKABLE void discard();
    // One of the two parts of what is staged, the rest staying (#471):
    // `owner` names a part, not a page. Free Up Space's part, or the
    // other part, every change not Free Up Space's, whichever page staged
    // it. All of it when only that part is staged. While a save runs: the
    // part that save is not writing goes now; the part it is writing only
    // while it waits for its pulled stick (#229), which it then stops,
    // and goes once it has. False when nothing could go: the save is
    // writing that part.
    Q_INVOKABLE bool discardPart(const QString &owner);
    Q_INVOKABLE void cancelWrite();
    // Stages one change that restores every backup the last save made,
    // then saves -- so undo gets the lock, the progress and the summary
    // for free. Refused while anything is staged, apart from edits only
    // stageAgain() staged, which go: they were part of that save.
    Q_INVOKABLE void undoLastSave();

    // Registry plumbing.
    void addRef() { ++m_refs; }
    void release();
    int refs() const { return m_refs; }
    // mountPoint: where a returned stick is mounted now. Elsewhere than this
    // session's root, the session stays where it was (stickBackElsewhere).
    void setStickPresent(bool present, const QString &identityStrength, const QString &mountPoint = QString());
    // The stick came back, but at another mount point than this session's.
    bool stickBackElsewhere() const { return m_stickBackElsewhere; }
    // The stick root of this session's catalogs, or empty.
    QString stickRoot() const;
    // Why nothing may be written to this session's stick now, or empty: it
    // came back elsewhere, came back matched by label and size only, or
    // the stick at its root is not the one the session was opened on.
    // save() refuses with it; so does a direct write on this library.
    QString notTheStickReason();
    // Whether the stick at the root now is another one than the changes are
    // for, by two numbers that differ. `at`: at that root, not the session's own.
    bool anotherStickThere(const QString &at = {});
    // Clears an untrusted return once the stick at the root verifies.
    void reverifyReturn();
    // Drops the cookie if nothing needs it any more (clean, no page open,
    // not writing). Returns true when the cookie was released.
    bool releaseLockIfUnneeded();
    void heartbeat();

signals:
    void stickSpaceChanged();
    void undoCopyLeftOutChanged();
    void stickLabelChanged();
    void stateChanged();
    void pendingChanged();
    void writeProgressChanged();
    void canUndoChanged();
    void stickPresenceChanged();
    // save() was called: emitted first, before anything is read or
    // refused, so a page can stage an edit it still has open in a field.
    void aboutToSave();
    // What Free Up Space removes was changed while its Save was owed: the
    // yes was for what was ticked then, and nothing brings those files back
    // (#650), so that Save is taken back and has to be asked again. Another
    // page's Save owed with it stays owed, for that page's part. `said` is
    // for the page to show, "" when nothing of it is staged any more.
    void owedSaveTakenBack(const QString &said);
    // A change is fully on the stick; controllers update their models.
    void changeApplied(const QString &changeId);
    void saveFinished(const QVariantMap &summary);
    // The staged changes of the pages other than Free Up Space are gone,
    // discarded: a page that keeps its own list of what it staged forgets
    // it. Not for Free Up Space's part discarded beside them (#471): its
    // lists follow pendingChanged.
    void changesDiscarded();
    // holder: {instanceId, hostname, pid, stickLabel, startedAtUtc}
    void lockRefused(const QVariantMap &holder);
    // A second page tried to stage into a library another page is already
    // editing. Nothing was staged.
    void editorConflict(const QString &owner, const QString &attempted);
    // A stage() or stageAll() came while a save writes: nothing was
    // staged, and message says why and what to do (writeRefusalText()).
    void writeRefused(const QString &message);

private:
    bool acquireLock();
    void releaseLock();
    void updateOwner();
    bool ownerRefused(const QString &owner) const;
    void onSaveFinished();
    // Why the save of `changes` may not start now (no library path is
    // checked by save()): the stick is not this session's, a change names
    // a place off it, or a direct write holds the library. "" for none.
    // `saysStaged` (may be null): whether it says itself that the changes
    // stay staged.
    QString saveRefusal(const std::vector<std::shared_ptr<PendingChange>> &changes, bool *saysStaged = nullptr);
    // Starts the worker that writes `changes` (all of m_changes, or one
    // half of them: see m_savingHalf). The refusals are asked before.
    void startSave(std::vector<std::shared_ptr<PendingChange>> changes);
    // Marks the other sticks' libraries the staged changes read as read
    // by this save (m_libraryReads), until it stops writing.
    void holdLibraryReads();
    // save() past its refusals: the halves, then startSave().
    void beginSave();
    // Save after an interrupted save (#232): the comparison of the stick
    // with what the cut-off save left, the restore, the check, then
    // beginSave(); any step that does not go ends the save with the
    // changes still staged (endCarryOn()).
    void startCarryOn();
    struct CarryOnComparison
    {
        enum class Found { Same, NoteUnreadable, NoteOther, Changed, Unknown, Unreadable, TimedOut, StickGone };
        Found found = Found::Same;
        std::vector<std::string> files;  // Found::Changed, Found::Unknown, Found::Unreadable
        // The note is gone or damaged, or names more than this save: the
        // pull may have done that, or another Seabass (#602). Only the files
        // tell, and one the save has no stamp of tells nothing.
        bool noteLost = false;
    };
    // The root of the stick the cut-off save wrote (m_cutOff is set).
    std::string cutOffStickRoot() const;
    void carryOnCompared(quint64 generation, const CarryOnComparison &comparison);
    void restoreForCarryOn();
    void checkBeforeCarryingOn();
    void carryOnChecked(quint64 generation, const std::vector<std::string> &problems);
    // `saysStaged`: `error` says itself that the changes are still staged.
    void endCarryOn(const QString &error, bool cancelled, bool restored, bool saysStaged = false);
    // Carry On refused because the cut-off save's backup is not as it left it.
    static QString carryOnBackupGoneText();
    // Carry On refused because another save has written the stick since.
    static QString changedSinceText();
    // The changes of m_changes that reshape the playlist tree (true) or do
    // not (false), in their order.
    std::vector<std::shared_ptr<PendingChange>> changesReshapingTree(bool reshaping) const;
    // A save waiting for its pulled stick that has written nothing (#229).
    bool waitingForPulledStick() const;
    // The discard chosen during the wait, in the summary of the save's end.
    void markDiscardedAfterWrite(QVariantMap &summary) const;
    // Whether a change is in the part being saved (m_savingPart).
    bool inSavingPart(const PendingChange &change) const;
    // The changes of m_changes in the part being saved, in their order.
    std::vector<std::shared_ptr<PendingChange>> changesInSavingPart() const;
    // The places on the stick the staged changes other than Free Up
    // Space's read when they are saved (stagedChangeNeeds()).
    std::vector<std::string> placesStagedChangesNeed() const;
    // One summary of the two halves of a save, the first saved: `second`
    // as the second half ended (or was refused).
    QVariantMap bothHalvesSummary(const QVariantMap &first, const QVariantMap &second) const;
    // What the changes still waiting say of the work a save wrote without
    // them (PendingChange::leftByOtherEdits), each after a space; empty
    // when none says anything.
    QString leftByOtherEdits() const;
    // Why the second half of a save (the tree edits) was never started;
    // added to the summary's notes, which say so and what to do next.
    enum class TreeEditsNotTried { Failed, Cancelled, OtherEditsLeft };
    static void addTreeEditsNotTriedNote(QVariantMap &summary, TreeEditsNotTried why);
    void setWriting(bool writing);
    void setWriteProgress(const QString &label, int current, int total);

    EditSessionRegistry *m_registry;
    QString m_libraryId;
    QString m_stickLabel;
    QString m_mountPoint;
    QString m_rekordboxPath;
    QString m_enginePath;
    infrastructure::backup::StickSpace m_stickSpace;
    bool m_stickSpaceMeasured = false;
    // Kept so the session can be torn down while a measurement is still
    // running; the task itself touches nothing but a path, so a watcher
    // going away with it is safe.
    QFutureWatcher<infrastructure::backup::StickSpace> m_stickSpaceWatcher;
    bool m_undoCopyLeftOut = false;
    QFutureWatcher<bool> m_undoCopyWatcher;
    std::vector<std::shared_ptr<PendingChange>> m_changes;
    // The ids stageAgain() staged last. One no longer in m_changes may
    // stay here: only those staged count.
    std::set<QString> m_stagedAgainIds;
    // How many of those the undo under way dropped, said when it ends.
    int m_droppedForUndo = 0;
    void noteDroppedForUndo(QVariantMap &summary, bool undone);
    QStringList m_lastSkippedIds;
    QStringList m_lastChangedSinceStagedIds;
    QStringList m_lastFoundDoneIds;
    QStringList m_lastReorderedIds;
    std::vector<UndoableBackup> m_lastBackups;
    // What each file the undo of m_lastBackups would put back looked like
    // when the save that made them ended (#413). A file without one (from
    // a save that did not finish, or one adopted from the stick's note)
    // is not compared.
    UndoFingerprints m_undoFingerprints;
    // m_lastBackups belong to a save that did not finish; see
    // adoptInterruptedSave() and undoLastSave().
    bool m_interruptedSave = false;
    // Where a Save after an interrupted save is (startCarryOn()).
    enum class CarryOn { None, Comparing, Restoring, Checking, Saving };
    CarryOn m_carryOn = CarryOn::None;
    // Which answer of a check (or its time limit) is still awaited.
    quint64 m_carryOnGeneration = 0;
    // A save of this session that a pull (or a write error) cut off and
    // whose rollback could not run either: what Carry On needs to put it
    // back, and only it. In a save of two halves that is the half that was
    // cut off: the first stands, and was reported as saved.
    struct CutOffSave
    {
        std::vector<UndoableBackup> backups;     // this save's, restored by Carry On
        std::set<std::string> ids;               // their record ids, all in the note
        std::set<std::string> allowedIds;        // what else the note may name
        CarryOnStamps stamps;                    // its files, as it last saw them
        // The first half's fingerprints of files this save wrote too: its
        // put-back brings them back to that content (#413).
        UndoFingerprints fingerprints;
    };
    std::optional<CutOffSave> m_cutOff;
    // What the runs cut off since the last finished save wrote (a save
    // that did not finish, an undo pulled halfway): the undo after them
    // takes these as Seabass's own (#413). Kept in this session only.
    CutOffWrites m_cutOffWrites;
    bool m_undoWasCutOff = false;   // the last run cut off was Undo Last Save
    // Files the undo asked about (undoQuestion), and those the person
    // then said yes to, for the next press only.
    UndoAsked m_undoAsked;
    UndoAsked m_undoAllowedOver;
    // m_lastBackups that are no part of m_cutOff (a first half's): after a
    // carry on they stay, so Undo Last Save still takes back the click.
    std::vector<UndoableBackup> m_carryOnKept;
    bool m_carryOnConfirmed = false;
    // Said at the head of the carry-on save's summary.
    QString m_carryOnNote;
    // Offers Undo for a save a pulled stick left unfinished, found by the
    // note the save leaves in the stick's backups folder.
    void adoptInterruptedSave();
    // Offers Undo for the last save of an earlier session on this library,
    // which the registry kept when that session went (#79). Asked first by
    // adoptInterruptedSave(), with the stick's backups folder.
    bool adoptKeptSave(const std::string &backupDir);
    // A save that did not finish and was saved over in another Seabass
    // since: the stick's note names another save, and none of `backups`,
    // which are there (#600). A note that is gone or damaged tells nothing,
    // the pull may have taken it: the offer stays, and Undo Last Save looks
    // at the files when pressed.
    static bool savedOverElsewhere(const std::string &backupDir, const std::vector<UndoableBackup> &backups);
    // Takes the offer for such a save away, once the stick is back.
    void forgetSaveSavedOverElsewhere();
    QFutureWatcher<SaveLoopResult> m_watcher;
    application::CancellationToken m_writeCancel;
    QString m_writeLabel;
    QString m_writeNotice;
    bool m_waitingToPutBack = false;
    int m_writeCurrent = 0;
    int m_writeTotal = 0;
    bool m_cancelRequested = false;
    int m_deletesTogether = 0;
    bool m_writing = false;
    // While a save runs: the places off this library its changes read
    // (PendingChange::sourcePaths), marked in the registry, so a restore
    // onto one of those sticks waits for the save (#342).
    std::shared_ptr<void> m_sourceReads;
    // The other sticks' libraries this save reads (libraryReadPaths), from
    // the moment it passes its refusals until it stops writing (#371).
    std::shared_ptr<void> m_libraryReads;
    bool m_writingPassively = false;
    QString m_backgroundTag;
    QString m_savingTag;
    QString m_savingStrongId;
    HeldStickLocks m_heldStickLocks;
    std::function<void()> m_saveHandledBy;
    bool m_saveOwed = false;
    QString m_owedSaveDropped;
    bool m_lockHeld = false;
    bool m_stickPresent = true;
    QString m_stickIdentityStrength;
    bool m_stickBackElsewhere = false;
    // strongStickIdentityAt(root) when first known; empty when it had none.
    QString m_stickIdentity;
    // Its USB serial, noted with it; empty when it told none.
    std::string m_stickSerial;
    // Notes both, once a strong id can be had.
    void noteStick();
    // A return that could not be trusted (elsewhere, or weak) was checked
    // since: the stick at the root is this one by its strong id.
    bool m_returnVerified = false;
    QVariantMap m_lastSummary;
    QString m_editorOwner;
    QString m_savingUnit;
    QString m_savingVerb;
    // Which editing page staged the changes this save writes (the first
    // change's owner; one save only ever holds one page's changes). In the
    // saveFinished summary as "owner", so a page open underneath another
    // can tell whose save landed and not say it as its own.
    QString m_savingOwner;
    bool m_savingUndo = false;
    int m_refs = 0;
    // The save running now waited for its stick to come back (#229): set
    // by its worker when the stick went.
    std::shared_ptr<std::atomic<bool>> m_waitedForStick;
    // Set by the same worker once its wait is over, whatever ended it:
    // from then on the save may be writing, and Discard Changes no longer
    // stops it.
    std::shared_ptr<std::atomic<bool>> m_waitOver;
    // The stick went while that save was past its wait (writing, or about
    // to): its return is not one the save waited for.
    bool m_pulledWhileWriting = false;
    // Discard Changes came while that save waited: the changes go once it
    // has stopped.
    bool m_discardAfterWrite = false;
    // One Save click with both playlist-tree edits (moves, new folders:
    // PendingChange::reshapesPlaylistTree) and other edits waiting runs
    // two saves back to back, each with its own backup: First the other
    // edits, which name playlists as the stick has them now, then Second
    // the tree edits, which name them as the other edits leave the tree.
    // None: one save of everything, as when only one kind waits.
    enum class SaveHalf { None, First, Second };
    SaveHalf m_savingHalf = SaveHalf::None;
    // Free Up Space's changes staged beside another page's are saved as a
    // part of their own (#471): the page whose part this save takes, ""
    // for a save of everything, from save()'s argument to the save's end
    // (through Carry On's put-back). The halves above split within it.
    QString m_savingPart;
    // The part of the Save a handler took (setSaveHandledBy), owedPart().
    QString m_owedPart;
    // Free Up Space's changes as they were when that Save was pressed.
    std::vector<std::weak_ptr<PendingChange>> m_owedFreeUp;
    std::vector<std::shared_ptr<PendingChange>> freeUpChanges() const;
    // After every change of what is staged: see owedSaveTakenBack().
    void checkOwedFreeUp();
    // discardPart() chose while the save of that part waited for its stick:
    // the part that goes once the save has stopped (as m_discardAfterWrite).
    QString m_discardPartAfterWrite;
    // placesStagedChangesNeed() folded, and the changes it was gathered from
    // (stagedChangeNeeds()).
    mutable application::PathsAtOrUnder m_needed;
    mutable std::vector<std::weak_ptr<PendingChange>> m_neededFor;
    // A save of this click replaced an earlier unfinished save's note that
    // could not be read: the click's next one deletes no backup either.
    bool m_replacedUnreadableNote = false;
    // The first half's summary and skipped ids while the second runs.
    QVariantMap m_firstHalfSummary;
    QStringList m_firstHalfSkippedIds;
    QStringList m_firstHalfChangedSinceStagedIds;
    QStringList m_firstHalfFoundDoneIds;
    QStringList m_firstHalfReorderedIds;
    // One bar for both halves (#58): each half's own count is drawn into
    // its stretch [m_barFrom, m_barTo) of a bar kBothHalvesBar long, so it
    // never runs back when the second half starts. m_barTo 0: one save,
    // its count shown as it comes.
    static constexpr int kBothHalvesBar = 1000;
    int m_barFrom = 0;
    int m_barTo = 0;
    int m_halfCurrent = 0;
    int m_halfTotal = 0;
    void setHalfProgress(const QString &label, int current, int total);
};

}  // namespace seabass::gui
