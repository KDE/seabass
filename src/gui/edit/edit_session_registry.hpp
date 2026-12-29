// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QJSEngine>
#include <QObject>

#include <atomic>
#include <functional>
#include <QPointer>
#include <QQmlEngine>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>

#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>

#include "application/ports/library_edit_lock_store.hpp"
#include "application/stick_identity.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/open_page_rows.hpp"

namespace seabass::gui
{

class MediaController;

// Process-wide owner of every LibraryEditSession, keyed by library id,
// and the one place that talks to the edit-lock store. QML reaches it as
// the EditSessionRegistry singleton; controllers via instance().
//
// Also the source of truth for the process guard (anyEditing/anyWriting)
// and for the "Read Only" state of other instances' libraries
// (lockedByOther, refreshed by refreshLocks()).
class EditSessionRegistry : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_SINGLETON
    Q_PROPERTY(bool anyEditing READ anyEditing NOTIFY stateChanged)
    // Whether anything writes a library now: a save, or a direct write.
    // A full stick backup does not count (#342): it only reads the stick
    // and writes its archive, so the player, the waveforms and the window
    // go on as usual meanwhile. A restore counts. What must still notice
    // a backup asks stickJobRunning.
    Q_PROPERTY(bool anyWriting READ anyWriting NOTIFY stateChanged)
    // A Save was pressed that runs later (LibraryEditSession::saveOwed).
    Q_PROPERTY(bool anySaveOwed READ anySaveOwed NOTIFY stateChanged)
    // Save All has saves still to start (saveAll): between two of them
    // nothing writes, and that is no end of Save All.
    Q_PROPERTY(bool savingAll READ savingAll NOTIFY savingAllChanged)
    // While Save on quit waits for a save already running (saveAllNext):
    // for which stick, and what follows. Empty otherwise.
    Q_PROPERTY(QString saveAllWaitText READ saveAllWaitText NOTIFY saveAllWaitsChanged)
    // How many writes run: each session saving, and each direct write held
    // (a hold nested on one library counted as often as it was taken). A
    // shared hold (HoldKind::Shared) is a read: it counts neither here nor
    // in anyWriting, and neither does a backup.
    // Read only; the window asks it to tell a listen pass running alone
    // from one running beside another write.
    Q_PROPERTY(int writesRunning READ writesRunning NOTIFY stateChanged)
    // How many libraries a DirectWriteHold has now, shared holds (a
    // recording being kept) included. Read only: a binding that asks
    // ejectRefusal() reads it to be asked again when a hold comes or goes
    // (#371), which writesRunning alone does not say for a shared hold.
    Q_PROPERTY(int heldLibraries READ heldLibraries NOTIFY holdsChanged)
    // Where writes run now, for a reader that only reads one stick's
    // library (the player's waveforms and queue, Beat Grids' rows): each
    // entry is the root of a stick, or of a library on the computer, that
    // is being written. A restore is a write only on the stick it writes
    // (and on the stick it reads its backup from, when it writes there
    // too), so browsing and playing another stick goes on meanwhile
    // (#342). A save is a write on its own stick. A backup is none. A
    // direct write that names no stick (a clone, a format, Matching's
    // listen pass, ...) is an empty entry: it holds every reader, as
    // anyWriting always did. anyWriting and writesRunning keep their
    // meaning for the whole window (quit and close, the DJ software
    // guard).
    Q_PROPERTY(QStringList writePlaces READ writePlaces NOTIFY stateChanged)
    // The roots of the sticks a restore is replacing right now, where
    // nothing is read either (#342, StickJobGate::Job::readsRefused): the
    // player stops a track from one (PlaybackController::readRefusedPlaces).
    // The target of a copy from another stick is one of them (#623).
    Q_PROPERTY(QStringList readRefusedPlaces READ readRefusedPlaces NOTIFY stateChanged)
    // The kind of activity holding a library right now, which the process
    // guard's warning words itself by (DjSoftwareGuardController): "staged"
    // when a session has the user's changes staged (lock held or dirty),
    // "operation" when only a write runs that staged nothing of the user's
    // (a direct write: the Matching listen pass, stick backup, clone, ...),
    // "" when nothing holds.
    Q_PROPERTY(QString holdingActivity READ holdingActivity NOTIFY stateChanged)
    // A full stick backup or a restore has a stick (StickJobGate), with a
    // library or a blank drive (#342).
    Q_PROPERTY(bool stickJobRunning READ stickJobRunning NOTIFY stateChanged)
    Q_PROPERTY(bool anyDirty READ anyDirty NOTIFY stateChanged)
    // A dirty session whose last save was cut off (#232): Save All then
    // first puts back what that save wrote, and the quit dialog says so.
    Q_PROPERTY(bool carryOnBeforeSave READ carryOnBeforeSave NOTIFY stateChanged)
    // The files those cut-off saves could not see when they ended, by name
    // (#232): the quit dialog names them, as its Save does not ask again.
    Q_PROPERTY(QStringList carryOnUnknownFiles READ carryOnUnknownFiles NOTIFY stateChanged)
    // Imports waiting their turn in an import queue (TrackImportController),
    // all pages together: closing the window drops them, so it asks first.
    Q_PROPERTY(int queuedImports READ queuedImports NOTIFY queuedImportsChanged)
    Q_PROPERTY(QStringList lockedByOther READ lockedByOther NOTIFY locksChanged)
    Q_PROPERTY(QObject *mediaController READ mediaController WRITE setMediaController NOTIFY mediaControllerChanged)
    Q_PROPERTY(seabass::gui::LibraryEditSession *stickRemovedSession READ stickRemovedSession NOTIFY
                   stickRemovedSessionChanged)
    // Set by the window while it is saving in order to quit: the page's
    // own summary dialog stays quiet and the window shows one instead.
    Q_PROPERTY(bool quitAfterSave READ quitAfterSave WRITE setQuitAfterSave NOTIFY quitAfterSaveChanged)
    // Set by the window as it quits, and never reset: nothing new starts
    // (the import queue).
    Q_PROPERTY(bool quitting READ quitting WRITE setQuitting NOTIFY quittingChanged)
    // Bumped whenever the record of unfinished restores (#232) is written,
    // so a binding on unfinishedRestoreAt() reads it again.
    Q_PROPERTY(int unfinishedRestoresRevision READ unfinishedRestoresRevision NOTIFY unfinishedRestoresChanged)

public:
    static EditSessionRegistry *instance();
    static EditSessionRegistry *create(QQmlEngine *, QJSEngine *);

    // Test seam: a registry over its own lock directory.
    explicit EditSessionRegistry(std::unique_ptr<application::LibraryEditLockStore> store, QObject *parent = nullptr);
    ~EditSessionRegistry() override;

    bool anyEditing() const;
    bool anyWriting() const;
    int writesRunning() const;
    QStringList writePlaces() const;
    // Whether a write runs on the stick (or computer library) `path` is
    // on: one of writePlaces covers it (writePlacesCover, write_places.hpp).
    // An empty path is covered only by a write that names no stick.
    Q_INVOKABLE bool writingAt(const QString &path) const;
    QStringList readRefusedPlaces() const;
    // Why `action` may not read the stick `path` is on now: a restore or a
    // copy is replacing it (#342). What, why and what next, as jobRefusal() says
    // it ("browse", "open", "play", "leave"); empty when reads of it are
    // allowed.
    Q_INVOKABLE QString readRefusal(const QString &path, const QString &action) const;
    bool stickJobRunning() const;
    // Why a backup or a restore may not start now: another one runs, in
    // this window (one at a time, #342). What, why and what next, as the
    // page shows it beside its disabled button; empty when one may start.
    QString stickJobStartRefusal() const;
    // What runs, as one sentence ("Seabass is backing up STICK right
    // now."), empty when no backup or restore runs.
    QString runningStickJobSentence() const;
    // The same, said through directWriteRefused() as well ("oneAtATime"),
    // for DirectWriteHold::acquire() to refuse a second job with.
    std::optional<QString> refuseSecondStickJob(const QString &libraryId);
    // Why a backup or a restore (`purpose`) of the stick at `root` may not
    // start now: an import of this process writes to it (its copy ahead
    // holds the stick's .write.lock, or its save copies the tracks), #342.
    // What, why and what next; empty when none does. The stick is named
    // from `libraryId` and `stickLabel` when given, else from the root.
    QString importStartRefusal(const QString &purpose, const QString &root, const QString &libraryId = {},
                               const QString &stickLabel = {}) const;
    // A stick went into StickJobGate or came out of it (DirectWriteHold):
    // stickJobRunning changed, also for a blank drive no lock was taken on.
    void announceStickJobChange() { emit stateChanged(); }
    // The name of the stick at `mountPoint` a backup or a restore has, as
    // its sentences say it: the job's own label, the stick list's, or the
    // folder's name.
    QString jobStickName(const QString &mountPoint) const;
    QString holdingActivity() const;
    bool anyDirty() const;
    // Every session with changes not saved: {libraryId, stickLabel}, for
    // the window to name after Save on quit.
    Q_INVOKABLE QVariantList dirtySessions() const;
    bool anySaveOwed() const;
    bool carryOnBeforeSave() const;
    QStringList carryOnUnknownFiles() const;
    QStringList lockedByOther() const { return m_lockedByOther; }
    QObject *mediaController() const;
    void setMediaController(QObject *controller);
    // Why the stick at mountPoint may not be ejected now: a save writes
    // to it, a backup or a restore has it, or any other DirectWriteHold
    // holds a library on it (a clone, a speed test, a recording being
    // kept, a format, a repair, #371). What runs, and what to do next.
    // Empty when nothing does. The media controller asks it before every
    // eject (MediaController::setEjectGuard), and the stick's row says it
    // on the Eject button (StickHeaderRow).
    Q_INVOKABLE QString ejectRefusal(const QString &mountPoint) const;
    // The sentence ejectRefusal() says for a hold of `activity`
    // (DirectWriteHold::setActivity) on the stick named `name`.
    static QString holdEjectSentence(const QString &activity, const QString &name);
    // What a save that runs in the background with `tag` does, as the
    // middle of a sentence ("syncing cue points on"), for every refusal
    // it causes (#371); empty for a tag of none of the long saves.
    static QString backgroundSaveDoing(const QString &tag);
    int heldLibraries() const;
    // What a DirectWriteHold that holds `libraryId` is doing, and where
    // (paths on the stick, or none), for ejectRefusal() (#371). One note
    // per hold, so two holds side by side on one library are each named
    // for as long as each lasts. The token for forgetHoldActivity(), or 0
    // when the library is not held. An empty `libraryId` notes a hold of
    // no library (a format of a blank drive) by its places alone.
    quint64 noteHoldActivity(const QString &libraryId, const QString &activity, const QStringList &places,
                             const QString &stickLabel);
    // The hold that noted `token` goes (DirectWriteHold, before it lets
    // go of the library).
    void forgetHoldActivity(const QString &libraryId, quint64 token);
    // What the window says when it is closed while an import copies its
    // tracks in the background (LibraryEditSession::saveInBackground), or
    // empty when no such copy runs.
    Q_INVOKABLE QString passiveWriteCloseText() const;
    // The sessions saving in the background for a page that may be gone
    // (Clean Up Duplicates): the window shows each one's progress, with a
    // Cancel (BackgroundSaveBar.qml).
    Q_PROPERTY(QVariantList backgroundSaves READ backgroundSaves NOTIFY stateChanged)
    QVariantList backgroundSaves() const;
    // The bar's words for a long save in the background (#371), one table
    // for every tag: what runs ("Syncing cue points on USB Stick X. Do not
    // remove the stick."), what Cancel says while it stops, and the page
    // the save came from, as the user knows it. `name` is "USB Stick X",
    // or empty for "the stick".
    Q_INVOKABLE QString backgroundSaveSummary(const QString &tag, const QString &name) const;
    Q_INVOKABLE QString backgroundSaveStopping(const QString &tag) const;
    Q_INVOKABLE QString backgroundSavePage(const QString &tag) const;
    // What the window asks when it is closed while such a save runs
    // (StickJobCloseGuard): "Seabass is syncing cue points on USB Stick X.
    // Close the window when the sync is done, or stop it now?"
    Q_INVOKABLE QString backgroundSaveCloseQuestion(const QString &tag, const QString &name) const;
    // backgroundSaveDoing(), for QML: "syncing cue points on".
    Q_INVOKABLE QString backgroundSaveDoingText(const QString &tag) const { return backgroundSaveDoing(tag); }
    // The row of a long save whose stick was pulled: cut off when it
    // writes, waiting for the stick before that (#229).
    Q_INVOKABLE static QString backgroundSaveGone(const QString &tag, const QString &name, bool writeStarted);
    // The sessions running one of those long saves now (barReportsSave),
    // for the window's close question.
    Q_PROPERTY(QVariantList longBackgroundSaves READ longBackgroundSaves NOTIFY stateChanged)
    QVariantList longBackgroundSaves() const;
    // The long saves whose end the bar says (Sync, Sync after rekordbox
    // export, beat grids): not "dedup", which has its own report.
    static bool barReportsSave(const QString &tag);
    // How a long save ended, for its line on the bar: {kind, text}, kind
    // one of "whole", "partial" (skips, warnings or notes: Show details),
    // "failed", "cancelled" and "pulled" (its stick went). Said with what
    // happened, why and what next; `staged` says whether a part is still
    // staged, which the next step depends on.
    static QVariantMap backgroundSaveResult(const QVariantMap &summary, const QString &name, bool pulled, bool staged,
                                            bool interrupted = false);
    // The lines of those saves that ended, kept until Close, the newest
    // last: {id, libraryId, tag, page, strongId, kind, text, staged,
    // summary}. A stick that saves again drops its old line.
    Q_PROPERTY(QVariantList backgroundResults READ backgroundResults NOTIFY stateChanged)
    QVariantList backgroundResults() const;
    // Close on a line.
    Q_INVOKABLE void dismissBackgroundResult(int id);
    // "Discard the rest" on a line: what is still staged goes, and so does
    // the line.
    Q_INVOKABLE void discardBackgroundRest(int id);
    // The library ids of those: a page asks whether the save is on ITS stick.
    Q_PROPERTY(QStringList backgroundSaveLibraryIds READ backgroundSaveLibraryIds NOTIFY stateChanged)
    QStringList backgroundSaveLibraryIds() const;
    int queuedImports() const;
    // `owner`'s queue holds `count` imports now; 0 forgets it.
    void setQueuedImports(const QObject *owner, int count);
    LibraryEditSession *stickRemovedSession() const { return m_stickRemovedSession; }
    bool quitAfterSave() const { return m_quitAfterSave; }
    void setQuitAfterSave(bool value);
    bool quitting() const { return m_quitting; }

    // A restore onto the stick at `mountPoint` that did not finish (#232):
    // {found, backupName}, {unknown} when the record cannot be read, or an
    // empty map (no record, or a stick without a strong id).
    Q_INVOKABLE QVariantMap unfinishedRestoreAt(const QString &mountPoint);
    int unfinishedRestoresRevision() const { return m_unfinishedRestoresRevision.load(); }
    // Called by UnfinishedRestoreStore after each write, from any thread.
    void noteUnfinishedRestoresChanged();
    void setQuitting(bool value);

    // A page opens its session for its lifetime (refcounted); no lock is
    // taken here -- that happens at the first staged change.
    // js-owner: C++, set where the session is made.
    Q_INVOKABLE seabass::gui::LibraryEditSession *openSession(const QString &libraryId, const QString &stickLabel,
                                                              const QString &rekordboxPath = QString(),
                                                              const QString &enginePath = QString());
    Q_INVOKABLE void closeSession(const QString &libraryId);
    // Lookup without a ref (controllers). Creates an idle session if none
    // exists, so a lazily-editing page (Browse's Add Cue) works too.
    // None for the library on a stick that is where an open page's own was
    // (anotherStickAt()): a controller asks by its page's path, and would
    // stage that page's edits for the wrong stick (#626). Who asks is not
    // known here, so it is so for everyone until those pages are closed.
    // js-owner: C++, set where the session is made.
    Q_INVOKABLE seabass::gui::LibraryEditSession *sessionFor(const QString &libraryId,
                                                             const QString &stickLabel = QString());
    Q_INVOKABLE bool hasSession(const QString &libraryId) const;
    // Whether every write running now only waits for another program, to
    // put a stick back as it was, and no other stick has unsaved changes:
    // the window may be closed then.
    Q_INVOKABLE bool onlyWaitingToPutBack() const;

    // The last save's undo, kept per library once its session is dropped
    // (#79): a page left and another opened is a new session, and Undo
    // Last Save, which the save's records on the stick still allow, must
    // not go with the old one. In memory only: after a restart nothing
    // says what changed on the stick since, so nothing is offered.
    struct KeptSave
    {
        std::vector<UndoableBackup> backups;
        bool interrupted = false;
        // The stick's backups folder of the session that saved, as
        // LibraryEditSession::stickBackupDir() names it.
        QString stickBackupDir;
        // LibraryEditSession::lastSaveFingerprints() (#413).
        UndoFingerprints fingerprints;
    };
    // Handed to the library's next session, once, when that session is on
    // the same stick folder; nullopt otherwise.
    std::optional<KeptSave> takeKeptSave(const QString &libraryId, const QString &backupDir);
    // Every record Undo Last Save could still restore on this library, a
    // live session's or a kept one's: what Free Up Space must leave alone.
    QStringList lastSaveBackupIds(const QString &libraryId) const;

    // The library id for any catalog path (PIONEER / Engine Library
    // folder) or stick root, via MediaController's identities -- also for
    // a stick that has since been pulled.
    Q_INVOKABLE QString libraryIdForPath(const QString &anyLibraryPath);
    // The library id at a mount point read from the mount itself, without
    // a media controller. Any thread.
    static QString libraryIdReadFromMount(const QString &mountPoint);
    // A task that stopped when its stick was pulled runs again by itself
    // now that the stick is back (PulledTaskRerun, #232): Main.qml says
    // `message` as a toast.
    void announceTaskRunsAgain(const QString &message) { emit taskRunsAgain(message); }
    // The library id of the drive that `folder` (any folder on it, not only
    // a catalog folder) is on: the id of its mount root. Empty when the
    // folder is not there.
    QString libraryIdOfDriveHolding(const QString &folder);
    Q_INVOKABLE QString mountPointForPath(const QString &anyLibraryPath) const;
    // The stick with this library id as it is listed now, found by the id
    // and not by where it was mounted: {stickLabel, rekordboxPath,
    // enginePath}, or an empty map when no mounted stick has that id (it was
    // pulled, or came back as another stick). For a button that opens a page
    // of "that stick" some time after it was named (#387).
    // With `expectedStrongId` (the stick's strong id taken when it mattered),
    // the stick found must have that very id, or nothing is found.
    Q_INVOKABLE QVariantMap mountedStickFor(const QString &libraryId, const QString &expectedStrongId = QString());

    Q_INVOKABLE bool isLockedByOther(const QString &libraryId);
    Q_INVOKABLE QVariantMap lockHolder(const QString &libraryId);
    // "Remove Lock": drops whoever's cookie, then refreshes.
    Q_INVOKABLE void removeLock(const QString &libraryId);

    // Direct write operations (full stick backup/restore/clone, format,
    // ...) take the same cookie for their duration so other instances see
    // the library as busy; false with the holder in lockHolder() when
    // another instance is editing it.
    // Also false, with directWriteRefused(), for a stick backup being
    // browsed: every direct writer -- backup, clone, restore, format,
    // Engine Library creation, pending-file deletion -- passes through
    // here, so this is the one place the read-only rule holds for all of
    // them, whichever page's button led here.
    //
    // Why a direct write was refused. Produced once, here, so no caller
    // has to re-derive it -- and so the "is there anything to show the
    // user" decision is made in one place rather than seven.
    struct Refusal
    {
        // NotTheStick: the stick at the write's place is not the one the
        // page read (writeRefusalFor); `message` says so. HeldInProcess:
        // another hold of this process, or the library's own save, keeps
        // the request out (#170, HoldKind); `message` says so.
        enum class Kind { Locked, ReadOnly, NotTheStick, HeldInProcess };
        Kind kind = Kind::Locked;
        QVariantMap holder;  // Locked only, and may still be empty -- see below
        QString message;     // NotTheStick and HeldInProcess only

        // True only when there is a holder to name. A lock attempt can
        // fail with nobody to report: an unparseable cookie, a lock
        // directory that cannot be written, or the holder releasing
        // between the attempt and the probe. A "locked by another
        // instance" dialog with a blank Held-by line and a Remove Lock
        // button for a lock nobody holds is worse than saying nothing,
        // which is what these paths did before.
        bool showsLockedDialog() const { return kind == Kind::Locked && !holder.isEmpty(); }
        // A ReadOnly refusal has already shown its own dialog, from
        // reportReadOnlyRefusal(). (A HeldInProcess one has too, from the
        // directWriteRefused emission in enterDirectWrite().) Callers show
        // nothing more for either. Not so for a shared hold:
        // enterSharedHold() shows nothing, its caller says what it says.
        bool isReadOnly() const { return kind == Kind::ReadOnly; }
    };

    // What a hold of a library keeps out of this process while it is
    // held, and is refused beside.
    enum class HoldKind {
        // A write that lets other plain ones nest; refused beside an
        // Exclusive or an ExclusiveOfWrites one only.
        Plain,
        // What DirectWriteHold::acquire() takes unless told otherwise: a
        // write refused while anyone has the library, a reader included,
        // and while the library's own save is writing (#170).
        Exclusive,
        // As Exclusive towards writes and saves, but beside readers: a
        // task that changes nothing a reader reads (Matching's listen
        // pass, which writes its own cache only, and a stick backup,
        // which reads the stick and writes the archive).
        ExclusiveOfWrites,
        // A read (a recording being kept, #231): refused while an
        // Exclusive holder has the library. Not a write: a save runs
        // beside it, and anyWriting and writesRunning do not count it.
        Shared,
    };
    // Takes the direct-write hold for a write (any kind but Shared), or
    // says why not; nullopt means the write may proceed.
    // `purpose` ("backup" or "restore") and `jobRoot`, the stick the job
    // has, when given: Eject of that stick is refused while the hold lasts
    // (ejectRefusal), and refusals beside it name the job (#402).
    std::optional<Refusal> enterDirectWrite(const QString &libraryId, const QString &stickLabel,
                                            HoldKind kind = HoldKind::Plain, bool writesStick = true,
                                            const QString &purpose = {}, const QString &jobRoot = {});
    // The Shared hold: the same cookie, so another instance keeps off the
    // library too. Emits nothing, also when refused, and a browsed backup
    // may be read. A Locked refusal without a holder means that the cookie
    // could not be made.
    std::optional<Refusal> enterSharedHold(const QString &libraryId, const QString &stickLabel);
    void leaveSharedHold(const QString &libraryId);
    // Whether a direct write or a shared hold has the library here, and so
    // needs its cookie (LibraryEditSession::releaseLock() leaves it then).
    bool hasDirectHold(const QString &libraryId) const;
    // Why a save of this library must not run now: a direct write holds
    // it in this process (a backup, a restore, a clone, ...), and the
    // sentence to refuse with. Empty when no direct write has the
    // library; a shared hold keeps no save out.
    // LibraryEditSession::save() refuses with it (#170).
    QString directWriteHoldRefusal(const QString &libraryId) const;
    // A backup's or a restore's sentences (#402), by its purpose
    // ("backup", "restore", "restore-source"): what holds the stick, and
    // after a refused write, that nothing was written and what to do next.
    static QString jobSentence(const QString &purpose, const QString &name);
    static QString jobNextStep(const QString &purpose);
    // What a backup or a restore that has a stick says to `action` on it
    // (#342): what holds the stick, and when to try again. One sentence
    // for the refusal and for the padlock or the disabled card before it.
    // `action`: "save", "eject", "format", "repair", "restore" (onto it),
    // "clone" (a library copied onto it), "copyFrom" (a library copied
    // from it), "freeUp", "speedTest" or "backup". The reads "browse",
    // "open" (any other page about it), "play", "leave" (a page open on
    // it is closed) and "saveFrom" (a save elsewhere that copies from it)
    // are refused only on a stick a restore or a copy is replacing
    // (#342; "leave" not by a copy): empty for every other job. The job is found by its
    // hold of `libraryId`, or on the stick at `mountPoint` or under the
    // library's edit session (a stick with no library has none). Empty when no job has the stick, and for
    // the job's own action: its card opens the job's page.
    Q_INVOKABLE QString jobRefusal(const QString &libraryId, const QString &action,
                                   const QString &mountPoint = QString()) const;
    // The job on that stick, found as jobRefusal() finds it: "backup",
    // "restore" (onto it), "restore-source" (from it), "clone" (a library
    // is copied onto it) or empty.
    Q_INVOKABLE QString stickJobKind(const QString &libraryId, const QString &mountPoint = QString()) const;
    static QString jobRefusalSentence(const QString &purpose, const QString &name, const QString &action);
    // Why the stick at `mountPoint` may not be formatted now: a backup or
    // a restore has it (StickJobGate), or a backup writes its archive to it
    // (placeJobAt, #371). Empty when none does.
    QString formatRefusal(const QString &mountPoint) const;
    // The job on a stick and the stick's name, for jobRefusal().
    std::pair<QString, QString> stickJobFor(const QString &libraryId, const QString &mountPoint) const;
    // The root of the stick in the stick list `folder` is on, or empty when
    // it is on none (the computer's own disk). A folder not made yet is
    // looked up by the nearest folder above it that is there.
    QString listedStickRootHolding(const QString &folder) const;
    // The same for any listed drive, one with no library on it included (a
    // blank stick or a plain USB disk chosen as the backup folder, #371).
    QString listedDriveRootHolding(const QString &folder) const;
    // Where the listed drive at `root` is: its mount point and its whole
    // disk ("/dev/sdc"), for a hold noted by its places alone (#371).
    QStringList drivePlaces(const QString &root) const;
    // A job noted by its places alone that covers `place` (the drive a
    // backup writes its archive to, noted as "backup-archive", #371): its
    // purpose and the drive's name, or empty when none does.
    std::pair<QString, QString> placeJobAt(const QString &place) const;
    // The purposes a job noted by its places alone has: "backup-archive"
    // (a backup written there), "archive-delete" and "archive-compact"
    // (the backups there being managed).
    static bool isDriveJob(const QString &purpose);
    // Tests: the root of the listed stick `folder` is on, empty for the
    // computer's own disk, in place of the drive the folder is really on
    // and the stick list (listedStickRootHolding, libraryIdOfDriveHolding).
    // A test's sticks are folders on the developer's disk. Empty restores
    // the real lookup.
    using StickRootOfFolder = std::function<QString(const QString &folder)>;
    static void setStickRootOfFolderForTesting(StickRootOfFolder lookup);
    // A restore reads a backup of this library from a file its own stick
    // does not hold (on the computer, or on another stick), #342. The
    // library is not held for that: its saves go on. Only a Clone or an
    // Update from its stick waits (copyFromRefusal), since that backs the
    // stick up first, into the very backup the restore reads. Given back
    // when the returned token goes. The token itself is empty: test
    // whether it is held by keeping it, not by its value.
    std::shared_ptr<void> holdArchiveRead(const QString &libraryId, const QString &stickLabel);
    // Why a Clone or an Update from the stick with this library (or at
    // `mountPoint`) may not start now, as jobRefusal() says it with
    // "copyFrom": a backup or a restore has that stick, or a restore reads
    // a backup of it (holdArchiveRead). Empty when it may. The card says
    // it before the click, CloneStickController::start() refuses with it.
    Q_INVOKABLE QString copyFromRefusal(const QString &libraryId, const QString &mountPoint = QString()) const;
    // Why the stick with this library, at `mountPoint`, cannot be compared
    // with another now (#348): a job, a save or another write has it, or its
    // last save did not finish, so that half of it would read as the DJ's
    // work. Empty when it can.
    QString compareRefusal(const QString &libraryId, const QString &mountPoint) const;
    // A Clone or an Update copies from the stick with this library, at
    // `mountPoint`, for as long as the returned token is held (#342).
    // What a restore asks before it starts (copyRunningRefusal): the copy
    // backs that stick up first, maybe into the very backup the restore
    // would read. Given back when the token goes. The token itself is
    // empty: test whether it is held by keeping it, not by its value.
    std::shared_ptr<void> holdCopyFrom(const QString &libraryId, const QString &mountPoint, const QString &stickLabel);
    // Why a restore may not start now because a copy from a stick it
    // touches runs, or empty. `action`: "restore" (onto that stick),
    // "restoreFrom" (the backup lies on that stick) or "restoreBackupOf"
    // (the backup is of that stick's library). The stick is found by its
    // library id or at `mountPoint`.
    QString copyRunningRefusal(const QString &libraryId, const QString &mountPoint, const QString &action) const;
    // A save of this process reads `sourcePaths` (PendingChange::
    // sourcePaths, another stick's files it copies) for as long as the
    // returned token is held (#342): a restore onto a stick one of them is
    // on waits (saveReadingRefusal). `reader`: what reads them, which the
    // refusal names. The token may be let go on any thread.
    enum class SourceReader { Save, CopyAhead };
    std::shared_ptr<void> holdSaveReadingFrom(const QStringList &sourcePaths,
                                              SourceReader reader = SourceReader::Save);
    // Why a restore onto the stick at `targetRoot` may not start now: a
    // save reads from it (holdSaveReadingFrom). What, why and what next;
    // empty when none does.
    QString saveReadingRefusal(const QString &targetRoot) const;
    // A save of the stick at `readerRoot` reads the libraries at `paths`
    // (PendingChange::libraryReadPaths) for as long as the returned token
    // is held (#371). Set and let go on the GUI thread, by the session.
    // `reader`: what reads them, which the refusal names. The token may
    // be let go on any thread: a worker's copy goes when the worker does.
    enum class LibraryReader { Save, MetadataBackup, ExportPrepare, BackupCompare };
    std::shared_ptr<void> holdLibraryReads(const QStringList &paths, const QString &readerRoot,
                                           const QString &readerId, const QString &readerLabel,
                                           LibraryReader reader = LibraryReader::Save);
    // Why a save of the stick at `ownRoot` whose changes read the
    // libraries at `paths` may not start now: a session saves the stick
    // one of them is on, its last save did not finish, or a direct write
    // has it. Places on the own stick never refuse. What, why
    // and what next; empty when nothing stands in the way.
    QString librarySourceRefusal(const QStringList &paths, const QString &ownRoot);
    // Why a save of the stick at `root` may not start now: another save
    // reads its library (holdLibraryReads). Empty when none does.
    QString libraryReadRefusal(const QString &root) const;
    // The same for a direct write to the library (enterDirectWrite()):
    // only a save that reads it refuses one.
    QString libraryReadBySaveRefusal(const QString &libraryId, const QString &stickLabel);
    // The ids of the libraries whose catalog folder is among `paths`.
    std::set<QString> librariesAt(const QStringList &paths);
    // What is known of the stick at a root: an id, and whether that id
    // tells one stick from every other. Strong: a filesystem UUID, a
    // hardware serial, or an opened folder's own id, as the stick list has
    // it. Weak: label and size, or anything from readStickHardwareInfo()'s
    // fallback, whose ids do not even agree with the stick list's for the
    // same stick.
    struct ProbedIdentity
    {
        QString id;
        bool strong = false;
        QString serial = {};  // tests: the USB serial beside `id`
    };
    ProbedIdentity probeStickIdentity(const QString &stickRoot);
    // The strong id of the stick at `stickRoot` now, or empty when there is
    // none to be had (weak, unlisted, nothing there). Every identity check
    // fails open on empty: it refuses only on two strong ids that differ,
    // so a stick that cannot be told apart is never refused for it (#114).
    QString strongStickIdentityAt(const QString &stickRoot);
    // All that is known of the stick at `stickRoot`, from the list; empty
    // for one that is not on it.
    application::StickIdentity stickIdentityAt(const QString &stickRoot) const;
    // The same asked of the system now, not of the list, which hears of a
    // stick going in or out a moment later. Only this stick is asked, and
    // it blocks while that one does not answer: for a thread that may be left
    // behind (application::lookWithin()), and safe there.
    static application::StickIdentity freshStickIdentityAt(const QString &stickRoot);
    // The sticks the pages open in the window read (#626), the pages under
    // the one in front too: `pages` lists {page, path, label}, one for each
    // library a page names. What stick is at a page's place is noted the
    // first time the page is listed there, and kept while the page is open:
    // its rows are that stick's, whatever is plugged in there later.
    // `showsReadBelow` is set for a page that shows what the page under it
    // read, and is as old as that (OpenPageRows).
    Q_INVOKABLE void setOpenPages(const QVariantList &pages);
    // Seabass formatted the drive that was `was`: it has a new number now,
    // and is no other stick for the pages that name it, which go on (#626).
    void driveFormatted(const application::StickIdentity &was);
    // Whether an open page at this library's place was opened for another
    // stick than the one there now. Fails open like strongStickIdentityAt():
    // a stick without any number is a known limit.
    Q_INVOKABLE bool anotherStickAt(const QString &anyLibraryPath) const;
    // The first open page's stick that has another in its place now:
    // {label, libraryId}, as they were when the page opened. Empty when
    // there is none.
    Q_INVOKABLE QVariantMap swappedStick() const;
    // Whether the stick of an open page was changed elsewhere since the page
    // read it (#628, OpenPageRows): the window says so above the page.
    Q_INVOKABLE bool rowsAreOld(QObject *page) const;
    // Whether it may have been, as nobody could compare.
    Q_INVOKABLE bool rowsMayBeOld(QObject *page) const;
    // The page is about to read its stick again.
    Q_INVOKABLE void pageReadsAgain(QObject *page);
    bool openPagesLookedAtForTesting() const { return m_openPageRows->idle(); }
    using StickIdentityProbe = std::function<ProbedIdentity(const QString &stickRoot)>;
    // Tests: stands in for the stick at a path, which in a test is a
    // folder on the developer's disk. Empty restores the real one.
    static void setStickIdentityProbeForTesting(StickIdentityProbe probe);
    // Why a direct write for the library locked as `lockId` under `path`
    // must not go ahead, or empty. A session on that library that refuses
    // (LibraryEditSession::notTheStickReason) wins. Otherwise, with a
    // session or without, `expectedStrongId` (strongStickIdentityAt when
    // the page read the stick) and the strong id at `path` now have to
    // agree when both are known: a session that holds no stick id says
    // nothing about the stick (#290).
    QString writeRefusalFor(const QString &lockId, const QString &path, const QString &expectedStrongId);
    Q_INVOKABLE bool tryEnterDirectWrite(const QString &libraryId, const QString &stickLabel);
    // Whether the listed library with this id is a stick backup being
    // browsed -- read-only. Explicit, so a caller refused by
    // tryEnterDirectWrite() can tell this apart from a held lock
    // instead of inferring it from an empty holder.
    Q_INVOKABLE bool isReadOnlyLibrary(const QString &libraryId) const;
    // Emits directWriteRefused() for a read-only library. Used by
    // LibraryEditSession::stage() as well as tryEnterDirectWrite(), so
    // one dialog (Main.qml) shows every such refusal.
    void reportReadOnlyRefusal(const QString &libraryId, const QString &label);
    Q_INVOKABLE void leaveDirectWrite(const QString &libraryId, bool succeeded = false);
    // The hold ends and nothing was written through it: the pulled-write
    // mark stays as it was, so a failed write beside or before it is still
    // warned about. `eraseMark` takes away a mark this hold itself
    // latched (enterDirectWrite on an id that had none).
    void leaveDirectWriteNothingWritten(const QString &libraryId, bool eraseMark);

    Q_INVOKABLE void refreshLocks();
    // carryOnAsked: the user was told that a session whose last save was
    // cut off first gets that save put back (carryOnBeforeSave). Without
    // it such a session refuses to save, and says why.
    //
    // One save after the other (#371): a stick whose library another
    // session's changes read is saved before that session, and the next
    // save starts when the one before has ended. Two sessions reading each
    // other: the second is not saved, and its summary says why. A save
    // that fails, is refused, is cancelled or meets a pulled stick stops
    // the saves that copy from its stick (directly or through another):
    // each ends with a summary saying it was not saved and why
    // (saveFinished). The saves of other sticks go on. A save already
    // running in the background on a stick that one of these copies from is
    // waited for, however it ends. quitAfterSave
    // turning false (the window stays open) ends Save All, without a
    // summary.
    Q_INVOKABLE void saveAll(bool carryOnAsked = false);
    bool savingAll() const { return !m_saveAllQueue.empty(); }
    QString saveAllWaitText() const;
    Q_INVOKABLE void discardAll();
    Q_INVOKABLE void acknowledgeStickReturned();

    // Session plumbing.
    application::LibraryEditLockStore &lockStore() { return *m_store; }
    const std::string &instanceId() const { return m_instanceId; }
    application::LibraryEditLock lockTemplate(const QString &libraryId, const QString &stickLabel,
                                              const QString &mountPoint) const;
    void sessionStateChanged();
    static QVariantMap holderToVariant(const std::optional<application::LibraryEditLock> &holder);

signals:
    void stateChanged();
    // A DirectWriteHold came or went, a shared one included (heldLibraries).
    void holdsChanged();
    void locksChanged();
    void sessionsChanged();
    void savingAllChanged();
    void saveAllWaitsChanged();
    void mediaControllerChanged();
    void stickRemovedSessionChanged();
    void backgroundResultsChanged();
    // The same stick, verified by hardware identity and back at its place,
    // came back while its "stick removed" notice was up: the notice has
    // been closed by itself (#232). The window says so in a short note.
    void stickReturnedQuietly(const QString &stickLabel, bool staged);
    void taskRunsAgain(const QString &message);
    void quitAfterSaveChanged();
    void quittingChanged();
    void oldRowsChanged();
    void unfinishedRestoresChanged();
    void queuedImportsChanged();
    // Forwarded from every session, for the window's quit flow.
    void saveFinished(const QString &libraryId, const QVariantMap &summary);
    // enterDirectWrite() refused a browsed backup, or a library another
    // task of this process is writing to or reading. Main.qml shows it.
    // `kind` says which refusal it was, so the dialog can give each its
    // own words: "readOnly" or "held".
    void directWriteRefused(const QString &libraryId, const QString &reason, const QString &kind);

public:
    // Whether a write to this library (any write but an edit session's
    // save, whose own StickRemovedDialog covers it) was running, or had
    // only just ended, when the stick went (issue #287): "direct", else "".
    // Latched when the write STARTS, since a write to a vanished drive
    // fails and lets go before the stick list hears of the pull. Cleared
    // when the stick is back, when the notice is dismissed, or a few
    // seconds after the write ends with the stick still there.
    Q_INVOKABLE QString writeWhenPulled(const QString &libraryId) const;
    Q_INVOKABLE void dismissPulledWrite(const QString &libraryId);
    void setWriteSettleMs(int ms) { m_writeSettleMs = ms; }
    // The stick presence events (public so a test can raise them).
    void onStickRemoved(const QString &libraryId, const QString &label);
    void onStickReturned(const QString &libraryId, const QString &identityStrength, const QString &mountPoint);

private:
    std::atomic<int> m_unfinishedRestoresRevision{0};
    EditSessionRegistry();
    LibraryEditSession *findSession(const QString &libraryId) const;
    LibraryEditSession *ensureSession(const QString &libraryId, const QString &stickLabel);
    // Drops a session nothing needs any more; its undo is kept.
    void dropIfIdle(LibraryEditSession *session);
    // The same for one no page has open, when an exact copy of its stick is
    // there now: the copy gets a session of its own (#626).
    void dropIfOfACopy(const QString &libraryId, const QString &root = {});
    // The sentence for a HeldInProcess refusal: another task is writing to
    // the library right now, or a recording from it is being saved as
    // FLAC, the one task that takes it Shared. Names the stick as
    // the stick list does, else by its session's label, the caller's, or
    // the id.
    QString heldInProcessSentence(const QString &libraryId, const QString &stickLabel) const;
    // What follows that sentence in a write's refusal: nothing was
    // written, and, beside a backup or a restore, what to do next.
    QString nothingWrittenSentence(const QString &libraryId) const;
    // The stick's name for a sentence: as the stick list has it, else its
    // session's label, `stickLabel`, or empty.
    QString stickNameFor(const QString &libraryId, const QString &stickLabel) const;
    // Gives the cookie back unless a hold or the session still needs it.
    void releaseCookieIfUnneeded(const QString &libraryId);

    std::unique_ptr<application::LibraryEditLockStore> m_store;
    std::string m_instanceId;
    std::string m_hostName;
    std::map<QString, LibraryEditSession *> m_sessions;
    std::map<const QObject *, int> m_queuedImports;
    std::map<QString, KeptSave> m_keptSaves;
    // libraryId -> its holds: how many writes are nested on it, the kind
    // of those (only Plain ones nest, so one kind says it for all), and
    // how many shared holds read it.
    struct DirectHolds
    {
        int writes = 0;
        bool anyFailed = false;  // a write on this library ended unwell since writes was last 0
        HoldKind writeKind = HoldKind::Plain;
        // Whether one of the writes changes the stick's library: until
        // writes is back at 0, also once the pulled-write mark is gone
        // (the stick mounted again by the task itself, the notice
        // dismissed).
        bool writesLibrary = false;
        int readers = 0;
        // A backup or a restore holding the library (#402): "backup" or
        // "restore", the stick it has, and its name as the job gave it.
        // Cleared when writes is back at 0.
        QString purpose;
        QString jobRoot;
        QString jobLabel;
        // Whether the job writes this library's stick: a restore's target
        // does, the stick it reads its backup from only when the backup
        // is on its own library's stick (writePlaces).
        bool jobWritesStick = false;
        // What each hold does and where, oldest first, for Eject
        // (noteHoldActivity, #371). Emptied when the library's last hold
        // goes.
        struct HoldNote
        {
            quint64 token = 0;
            QString activity;
            QStringList places;
            QString label;
        };
        std::vector<HoldNote> notes;
        bool any() const { return writes > 0 || readers > 0; }
        void forgetActivity() { notes.clear(); }
    };
    std::map<QString, DirectHolds> m_directHolds;
    // Where a write ran and how many did when stateChanged was last sent.
    QStringList m_placesWritten;
    int m_writesSeen = 0;
    // Drops the read copies of the databases a write has just ended on
    // (infrastructure::StickReadSnapshots, #110), and leaves those of a
    // stick another write is still on (#505).
    void forgetReadsOfWritten();
    // library id -> "direct" while a direct write has the library or has just ended, see writeWhenPulled().
    std::map<QString, QString> m_pulledWrites;
    // library id -> the restores reading a backup of it, and its stick's
    // name as the backup says it (holdArchiveRead).
    struct ArchiveReads
    {
        int count = 0;
        QString stickLabel;
    };
    std::map<QString, ArchiveReads> m_archiveReads;
    // library id -> the copies running from its stick, where that stick
    // is mounted and its name (holdCopyFrom).
    struct CopiesFrom
    {
        int count = 0;
        QString mountPoint;
        QString stickLabel;
    };
    std::map<QString, CopiesFrom> m_copiesFrom;
    // The saves reading from other sticks (holdSaveReadingFrom), by a
    // number of their own.
    struct SourceReads
    {
        QStringList paths;
        SourceReader reader = SourceReader::Save;
    };
    std::map<int, SourceReads> m_saveReads;
    // The libraries whose last save did not finish and was not put back.
    std::set<QString> unfinishedSaves() const;
    struct LibraryReads
    {
        QStringList paths;
        QString readerRoot;
        QString readerId;
        QString readerLabel;
        LibraryReader reader = LibraryReader::Save;
    };
    std::map<int, LibraryReads> m_libraryReads;
    // saveAll()'s saves not yet ended, the one running first.
    std::vector<QString> m_saveAllQueue;
    bool m_saveAllCarryOn = false;
    bool m_saveAllStarting = false;
    // The save in hand is owed and not yet running (saveAllNext).
    bool m_saveAllOwed = false;
    // The save in hand copies from a stick a save already running writes,
    // and starts when that has ended (saveAllNext).
    bool m_saveAllWaits = false;
    void setSaveAllWaits(bool waits);
    // Starts the next of Save All's saves, or ends Save All.
    void saveAllNext();
    // After `after`'s save did not finish (`reason`: "failed", "refused",
    // "cancelled"), the saves that copy from its stick, directly or through
    // another, are not started and say so; the others go on. Empty reason
    // or no session: Save All ends silently.
    void endSaveAll(LibraryEditSession *after, const QString &afterName, const QString &reason);
    // Whether a change staged in `reader` reads the library on `root`.
    static bool readsFromStick(LibraryEditSession *reader, const QString &root);
    int m_nextLibraryRead = 0;
    int m_nextSaveRead = 0;
    quint64 m_nextHoldNote = 0;  // see noteHoldActivity()
    // Notes of holds that hold no library (a format of a blank drive): only
    // their places say where they work (#371).
    std::vector<DirectHolds::HoldNote> m_looseNotes;
    // See backgroundResults().
    struct BackgroundResult
    {
        int id = 0;
        QString libraryId;
        QString tag;
        QString stickName;
        QString strongId;
        QVariantMap summary;
        bool pulled = false;
        QPointer<LibraryEditSession> session;
        // What the save left staged, by identity: a change staged again
        // under the same id later is another staging, not this rest.
        std::vector<std::weak_ptr<PendingChange>> rest;
        // It failed with the stick still listed: a pull reported just
        // after may be what failed it (see onStickRemoved).
        bool mayBePulled = false;
        qint64 endedAtMs = 0;
    };
    // The rest still staged, and whether it is all that is staged.
    std::vector<std::shared_ptr<PendingChange>> restStillStaged(const BackgroundResult &result) const;
    bool restIsAllStaged(const BackgroundResult &result) const;
    std::vector<BackgroundResult> m_backgroundResults;
    // How long after a failed save a pull is taken as what failed it.
    static constexpr qint64 PulledAfterFailureMs = 10000;
    int m_nextBackgroundResult = 0;
    void noteBackgroundResult(const QString &libraryId, LibraryEditSession *session, const QVariantMap &summary);
    int m_writeSettleMs = 3000;
    bool libraryPresent(const QString &libraryId) const;
    QStringList m_lockedByOther;
    QPointer<MediaController> m_mediaController;
    QPointer<LibraryEditSession> m_stickRemovedSession;
    // See setOpenPages().
    struct PageStick
    {
        QPointer<QObject> page;
        QString root;
        QString label;
        QString libraryId;
        application::StickIdentity stick;
        bool formatted = false;  // by Seabass, since: it has another number now
        bool showsReadBelow = false;
    };
    bool swapped(const PageStick &opened) const;
    std::vector<PageStick> m_pageSticks;
    OpenPageRows *m_openPageRows = nullptr;  // a child
    QTimer m_heartbeat;
    bool m_quitAfterSave = false;
    bool m_quitting = false;
};

}  // namespace seabass::gui
