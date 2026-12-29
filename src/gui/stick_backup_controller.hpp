// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QElapsedTimer>
#include <QFutureWatcher>
#include <QObject>
#include <QQmlEngine>
#include <QString>
#include <QVariantMap>

#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "gui/async_request.hpp"
#include "gui/transfer_keep_alive.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/compact_stick_backup.hpp"
#include "domain/transfer_estimate.hpp"
#include "gui/edit/direct_write_hold.hpp"
#include "gui/edit/pulled_task_rerun.hpp"
#include "infrastructure/system/stick_hardware_info.hpp"

namespace seabass::gui
{

// Wraps application::BackupStick / CompactStickBackup for the per-stick
// "Full Stick Backup" page (StickBackupPage.qml). Every operation runs on
// a worker thread; progress arrives through queued calls back onto this
// object. The page never has to know a file path: configure() derives the
// stick root from the paths the hub already has and the archive location
// from the app setting.
//
// Untyped `controller` property on the page side, so tst_StickBackupPage
// .qml can stand in a plain JS object for all of this.
class StickBackupController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QString stickLabel READ stickLabel NOTIFY configuredChanged)
    Q_PROPERTY(QString stickRoot READ stickRoot NOTIFY configuredChanged)
    Q_PROPERTY(QString archivePath READ archivePath NOTIFY configuredChanged)
    // What this backup is called, and so which archive the next run
    // writes: setting it never moves or renames a file. A name no archive
    // carries yet starts a new full backup under it, while the stick's
    // existing backup stays as it is; a name one of this stick's archives
    // carries goes back to that one and updates it; a name another
    // stick's archive carries is the collision nameCollidedWith reports.
    // Written into the manifest of the archive it names.
    Q_PROPERTY(QString backupName READ backupName WRITE setBackupName NOTIFY backupNameChanged)
    // Non-empty when the plain "<name>.zip" is already another stick's
    // backup: the label of that other stick. The archive path has been
    // moved to the next free name, and this is what to say about it.
    Q_PROPERTY(QString nameCollidedWith READ nameCollidedWith NOTIFY configuredChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(bool backingUp READ backingUp NOTIFY busyChanged)
    Q_PROPERTY(bool previewing READ previewing NOTIFY busyChanged)
    Q_PROPERTY(QString activity READ activity NOTIFY busyChanged)  // "", "backup", "verify", "compact", "decide"
    // Progress of the running backup / verify / compaction.
    Q_PROPERTY(QString phase READ phase NOTIFY progressChanged)
    Q_PROPERTY(qlonglong filesDone READ filesDone NOTIFY progressChanged)
    Q_PROPERTY(qlonglong filesTotal READ filesTotal NOTIFY progressChanged)
    Q_PROPERTY(qlonglong bytesDone READ bytesDone NOTIFY progressChanged)
    Q_PROPERTY(qlonglong bytesTotal READ bytesTotal NOTIFY progressChanged)
    Q_PROPERTY(double bytesPerSecond READ bytesPerSecond NOTIFY progressChanged)
    Q_PROPERTY(int etaSeconds READ etaSeconds NOTIFY progressChanged)
    Q_PROPERTY(double progressFraction READ progressFraction NOTIFY progressChanged)  // share of the work done, -1 = not known: use the bytes
    Q_PROPERTY(bool waiting READ waiting NOTIFY progressChanged)  // nothing moved for a whole window
    Q_PROPERTY(QString currentFile READ currentFile NOTIFY progressChanged)
    // What the page shows when idle (all QVariantMaps so a test can fake
    // them as plain objects): the previous backup, the pending changes,
    // the dead-space report.
    Q_PROPERTY(QVariantMap lastBackup READ lastBackup NOTIFY previewChanged)
    Q_PROPERTY(QVariantMap sinceLastBackup READ sinceLastBackup NOTIFY previewChanged)
    Q_PROPERTY(QVariantMap deadSpace READ deadSpace NOTIFY previewChanged)
    // "" or the name of the DJ software that blocks a backup right now.
    Q_PROPERTY(QString blockedBy READ blockedBy NOTIFY previewChanged)
    // The stick is mounted read-only: this backup is still worth making
    // -- reading is all a backup does -- but what comes off a damaged
    // filesystem is whatever survived, so the page says so before the
    // press and the archive carries the mark afterwards.
    Q_PROPERTY(bool stickReadOnly READ stickReadOnly NOTIFY previewChanged)
    Q_PROPERTY(bool pendingCancelDecision READ pendingCancelDecision NOTIFY pendingCancelDecisionChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorMessageChanged)
    Q_PROPERTY(QString statusMessage READ statusMessage NOTIFY statusMessageChanged)
    // A backup that had written its archive onto a stick when that stick
    // went, and the very stick is back and checked clean (#232, class B).
    Q_PROPERTY(bool canCarryOn READ canCarryOn NOTIFY carryOnChanged)

public:
    explicit StickBackupController(QObject *parent = nullptr);
    // Tests: stands in for reading the stick at a path, which in a test is
    // a folder on the developer's disk. Called off the GUI thread. Empty
    // restores the real one.
    using StickReader = std::function<infrastructure::system::StickHardwareInfo(const QString &stickRoot)>;
    static void setStickReaderForTesting(StickReader reader);
    // Tests: called for every progress step of Back Up Now, on the worker
    // thread and before the steps are thinned out for the page, with the
    // run's token. A test cancels from here at an exact point; a cancel
    // through the page's queued progress can arrive after a fast run has
    // finished. Empty turns it off. backUp() takes a copy when it starts,
    // so setting or clearing it during a run changes only later runs.
    using BackupProgressHook = std::function<void(const application::BackupProgress &, application::CancellationToken &)>;
    static void setBackupProgressHookForTesting(BackupProgressHook hook);
    // Tests: called on the worker thread as Verify starts, before the
    // archive is read, with the run's token. A test holds Verify busy here
    // or changes the archive. Empty turns it off; verify() takes a copy.
    using VerifyHook = std::function<void(const std::filesystem::path &archive, application::CancellationToken &)>;
    static void setVerifyHookForTesting(VerifyHook hook);
    PulledTaskRerun &rerunForTesting() { return m_rerun; }
    // A pull heard only just after the run ended still counts when the run
    // broke off the way a stick that went makes it (#232).
    // KeptPartial and Failed: how a run whose stick went ends.
    static bool endedByAPull(application::BackupOutcomeStatus status);
    // Compact that failed because the drive with the backup went (#232
    // S7c): the backup's folder is gone. And what the page then says.
    static bool compactionPulled(const QString &archive);
    static QString compactionPulledMessage();
    // Something could still run again or be offered (StickJobs: a page
    // closed meanwhile drops it and says so).
    bool rerunPending() const { return m_rerun.pending(); }
    // A stick was really pulled: its return is waited for, or Carry On is
    // offered. Not a late pull merely listened for after a failed write.
    bool rerunHeardAPull() const { return m_rerun.waiting() || m_rerun.carryOnOffered(); }
    void dropRerun();
    // Tests: ends a backup run of `activity` ("backup", "keep" or
    // "discard") with `outcome`, as onRunFinished does, without running one:
    // the same messages and the same outcome().
    void finishBackupForTesting(const QString &activity, const application::BackupStickOutcome &outcome);
    ~StickBackupController() override;

    QString stickLabel() const { return m_stickLabel; }
    QString stickRoot() const { return m_stickRoot; }
    QString archivePath() const { return m_archivePath; }
    QString backupName() const { return m_backupName; }
    QString nameCollidedWith() const { return m_nameCollidedWith; }
    void setBackupName(const QString &name);
    bool busy() const { return !m_activity.isEmpty(); }
    bool backingUp() const { return m_activity == QStringLiteral("backup"); }
    bool previewing() const { return m_preview.busy(); }
    QString activity() const { return m_activity; }
    QString phase() const { return m_phase; }
    qlonglong filesDone() const { return m_filesDone; }
    qlonglong filesTotal() const { return m_filesTotal; }
    qlonglong bytesDone() const { return m_bytesDone; }
    qlonglong bytesTotal() const { return m_bytesTotal; }
    double bytesPerSecond() const { return m_bytesPerSecond; }
    int etaSeconds() const { return m_etaSeconds; }
    double progressFraction() const { return m_progressFraction; }
    bool waiting() const { return m_waiting; }
    QString currentFile() const { return m_currentFile; }
    QVariantMap lastBackup() const { return m_lastBackup; }
    QVariantMap sinceLastBackup() const { return m_sinceLastBackup; }
    QVariantMap deadSpace() const { return m_deadSpace; }
    QString blockedBy() const { return m_blockedBy; }
    bool stickReadOnly() const { return m_stickReadOnly; }
    bool pendingCancelDecision() const { return m_pending != nullptr; }
    QString errorMessage() const { return m_errorMessage; }
    QString statusMessage() const { return m_statusMessage; }

    // rekordboxPath/enginePath are the per-stick paths every hub page
    // already carries (PIONEER/ and Engine Library/); either's parent is
    // the stick root. backupDirectory is AppSettingsController's
    // stickBackupDirectory. Triggers refresh().
    Q_INVOKABLE void configure(const QString &stickLabel, const QString &rekordboxPath, const QString &enginePath,
                               const QString &backupDirectory);
    Q_INVOKABLE void refresh();
    // Asks first, through halfRestoredStick(), when Seabass remembers a
    // restore onto this stick that did not finish (#232): a backup of it
    // would keep the half-restored state, and over the very backup the
    // restore came from it replaces the good copy.
    Q_INVOKABLE void backUp();
    // The answers to halfRestoredStick(): back it up as asked, or into a
    // new backup file beside the one the restore came from. `archive` is the
    // backup the question was about (its "archive"): for another one it is
    // asked again.
    Q_INVOKABLE void backUpAnyway(const QString &archive);
    Q_INVOKABLE void backUpToNewFile();
    Q_INVOKABLE void cancel();
    // Renders this archive's history to a text file and hands it to the
    // system's editor. Reports through actionFeedback rather than
    // returning: the interesting failures ("no history yet", "cannot be
    // read") are things to say, not values to branch on.
    Q_INVOKABLE void openChangelog();
    // Take the colliding name after all, by deleting the other stick's
    // archive first. Destructive and explicitly asked for: updating it
    // in place would be worse, because the diff would record every file
    // of the other stick as removed and call the result a backup.
    Q_INVOKABLE void replaceCollidingBackup();
    // Re-runs the action lockRefused() stopped, after "Remove Lock".
    Q_INVOKABLE void retryLockedAction() { m_writeHold.retryLockedAction(); }
    Q_INVOKABLE void keepPartial();
    Q_INVOKABLE void discardPartial();
    Q_INVOKABLE void verify();
    // Removes the backup Verify found damaged, and its journal: `path` and
    // `stamp` as verifyFailed() gave them, never the one the page points at
    // by now (#649). Refused in words when the file changed since Verify
    // looked at it: it may be a newer, good backup. Takes the stick's edit
    // lock like any other write to the archive.
    Q_INVOKABLE void deleteBackup(const QString &path, const QString &stamp);
    // Path, size and time of the backup at `path`, to tell it changed.
    static QString stampOf(const QString &path);
    // What Verify says when entries of the backup at `path` were read with a
    // wrong checksum: which, and what to do, as it may have been the read.
    static QString damagedBackupMessage(const QString &path, const std::vector<std::string> &damaged);
    // The stick the page was opened on, when that can be told for certain.
    QString stickIdAtRead() const { return m_stickIdAtRead; }
    // Synchronous and cheap (reads the central directory only) -- the
    // numbers the compaction dialog shows before the user commits.
    Q_INVOKABLE QVariantMap compactionPreflight();
    Q_INVOKABLE void compact();
    Q_INVOKABLE void openArchiveFolder();
    // The user pressed "Carry On": the page reads the stick again and
    // shows what the next backup does; nothing is written until Back Up.
    Q_INVOKABLE void carryOn();
    bool canCarryOn() const { return m_rerun.carryOnOffered() && !busy() && !m_pending; }

signals:
    void carryOnChanged();
    void configuredChanged();
    void backupNameChanged();
    void busyChanged();
    void progressChanged();
    void previewChanged();
    void pendingCancelDecisionChanged();
    void errorMessageChanged();
    void statusMessageChanged();
    // Fires on every outcome. A signal rather than a diffed property: the
    // same message twice in a row is two outcomes, and a property that did
    // not change would announce the second one to nobody.
    void actionFeedback(const QString &message, bool isError);
    // Another instance is editing this stick's library (its archive on
    // disk is part of it); nothing was started. retryLockedAction()
    // re-runs the refused action after "Remove Lock".
    void lockRefused(const QVariantMap &holder, const QString &libraryId);
    // Verify found the backup unreadable or its files not matching what
    // was written. `detail` is one sentence naming what failed and the file.
    // Not raised for a verify the user cancelled. `backup` is what was
    // verified, whatever the page points at by now (#649): its "path" and
    // "stamp", for deleteBackup(); "deleteRefusal", why it is not deleted
    // here, or ""; "stickId", the stick whose page asked for it, "" when
    // that could not be told; and "anotherStickThere": another stick is at
    // that place now, so its page does not ask.
    void verifyFailed(const QString &detail, const QVariantMap &backup);
    // backUp() asked first: this stick is only partly restored, as far as
    // Seabass knows. `sameBackup` says the backup it would update is the
    // one the restore came from; `backupName` names that one; `unknown`
    // says the record could not be read, so Seabass cannot tell.
    void halfRestoredStick(const QVariantMap &info);
    // How a run ended, once it has, for the bar a job shows on every page
    // (StickJobs, #342): `kind` is "done", "unread" (it finished, but
    // `unread` files, or with 0 a part of the stick, could not be read),
    // "filesUnread" (it finished, but some files could not be read, none of
    // them with an earlier copy to keep), "cancelled", "kept", "discarded", "removed" (the stick went and what
    // was copied is kept), "removedUnchanged" (it went and the backup is as
    // it was) or "failed"; `message` is what actionFeedback said last, or
    // the status line. Not raised for a run that stopped to ask keep or
    // discard (pendingCancelDecision says that).
    void outcome(const QString &kind, const QString &message, int unread);

private:
    // Takes this stick's edit lock for a run; emits lockRefused() and
    // returns false when another instance holds it.
    // A pull of the stick during the task counts as a pulled write only
    // when the archive is on that stick (archiveOnStick()); otherwise the
    // task only reads it.
    // `drivePurpose`: what the drive the archive goes to is held as, by its
    // places (#371): "backup-archive" while a backup is kept or discarded,
    // "archive-delete" and "archive-compact" for managing the backups.
    // `archive`: the file it works on, here and below; empty for the page's.
    bool enterDirectWrite(std::function<void()> retry, DirectWriteHold::Kind kind = DirectWriteHold::Kind::Exclusive,
                          const QString &drivePurpose = QStringLiteral("backup-archive"), const QString &archive = {});
    bool archiveOnStick(const QString &archive = {}) const;
    QString archiveFolder(const QString &archive) const;
    // Another listed stick the archive is written to, as {root, library
    // id}; empty when the archive is on this stick or on the computer
    // (#371). Held with this stick, so that stick does not save and is not
    // ejected while the backup writes to it.
    std::pair<QString, QString> archiveStick(const QString &archive = {}) const;
    // Notes the listed drive the archive goes to, if another one, by its
    // places for the next acquire() (DirectWriteHold::setJobPlaces, #371).
    void holdArchiveDrive(const QString &purpose, const QString &archive = {});
    // The drive the archive is on when not this stick, by its listing.
    QString archiveDriveRoot() const;
    // Path, size and time of the archive, to tell it changed.
    QString archiveStamp() const;

    struct PreviewResult;
    struct RunResult;

    application::BackupStickOptions baseOptions() const;
    void setActivity(const QString &activity);
    void setErrorMessage(const QString &message);
    void setStatusMessage(const QString &message);
    void applyProgress(const application::BackupProgress &progress);
    void keepEstimateAlive();
    void applySimpleProgress(const QString &phase, qlonglong bytesDone, qlonglong bytesTotal, qlonglong filesDone = 0,
                             qlonglong filesLeft = 0);
    void resetProgress();
    void refreshPreview(bool restart);
    void onPreviewFinished(const std::shared_ptr<PreviewResult> &result, const QString &thrown);
    void onRunFinished();
    void finishOutcome(const application::BackupStickOutcome &outcome);
    // The archive the page's name points at, numbered for a collision
    // (1 is the plain name). See m_archiveChosenByName.
    QString namedArchivePath(int attempt) const;
    // Only for an archive found under the stick's label whose manifest
    // carries a name of its own: see onPreviewFinished.
    bool renameArchiveTo(const QString &target);

    QString m_stickLabel;
    QString m_stickRoot;
    QString m_archivePath;
    QString m_backupName;
    // True while m_backupName is only the default (the stick's label) that
    // configure() put there, so a stored name may still replace it. A typed
    // name never may -- see setBackupName.
    bool m_backupNameIsDefault = false;
    // The last preview could not read the stick or its backup: a stick that
    // is back is looked at again.
    bool m_notRead = false;
    // m_errorMessage is what a preview found, and goes when one finds it no
    // more. What a run, Verify Backup or a refusal said is never that.
    bool m_errorIsPreviews = false;
    // A run's refusal to update another stick's backup, without its advice.
    QString m_anotherSticksMessage;
    // Whether a preview has come back and said what name this stick's
    // backup already carries. Until it has, the default in the field is
    // not something to write down: see baseOptions().
    bool m_previewSettled = false;
    // The first backup the name collided with, the one "Replace it" names
    // and deletes: its stick's label, its file and its stick's identifier.
    QString m_nameCollidedWith;
    QString m_collidedArchivePath;
    std::string m_collidedStickIdentifier;
    // The archive the page took because it has this stick's identifier or
    // its library, whatever its file name: see BackupStickOptions::laterName.
    // Empty when the path is the stick's label or a typed name.
    QString m_adoptedArchivePath;
    // True once a name was typed: the archive is then the one that name
    // points at, and nothing else. Until then the page targets the
    // stick's label and adopts this stick's backup wherever the folder
    // has it, which is how a page that just opened finds it; after a typed
    // name that same search would quietly swap the new backup the person
    // asked for back to the old one.
    bool m_archiveChosenByName = false;
    // A name was typed while a run was writing: retarget when it ends.
    bool m_retargetAfterRun = false;
    void retargetToTypedName();
    // Forgets what the page knows about the archive it pointed at (its
    // backup, what changed since, its dead space), for when m_archivePath
    // moves to another file. Nothing is known about that one until its
    // preview says; emits previewChanged when something was forgotten.
    void forgetArchiveState();
    // How many names were tried: 1 is the plain one. Kept so a refresh
    // does not walk the sequence again from the start each time.
    int m_archiveAttempt = 1;
    QString m_backupDirectory;
    // The name the archive on disk already carries, so an edit can be
    // told apart from a page that simply loaded.
    QString m_savedBackupName;
    DirectWriteHold m_writeHold;
    // A backup cut off by a pull runs again, or offers Carry On, once the
    // very stick is back (#232).
    PulledTaskRerun m_rerun;
    // archiveStamp() when Carry On was offered.
    QString m_archiveAtOffer;
    // The run's archive is written onto a stick (this one or another):
    // a pull leaves it half written, so the run offers Carry On.
    bool m_archiveOnAStick = false;
    // Which stick was there when the page was opened on it, when that can
    // be told for certain (strongStickIdentityAt). A backup of another one
    // is refused, and the page then starts over with the one that is there.
    QString m_stickIdAtRead;
    // The backup the user chose to update from a half-restored stick
    // anyway (#232). Good for the next run only, and only for that file:
    // the run checks the file it finally writes against it.
    QString m_halfRestoredConfirmedArchive;
    // New Backup on a half-restored stick: the next run creates this file,
    // or writes nothing. It never moves to another backup.
    QString m_newArchiveOnly;
    bool askIfHalfRestored();
    QString m_stickIdentifier;
    QString m_legacyStickIdentifier;
    QString m_rekordboxPath;
    QString m_enginePath;
    QString m_activity;
    QString m_phase;
    qlonglong m_filesDone = 0;
    qlonglong m_filesTotal = 0;
    qlonglong m_bytesDone = 0;
    qlonglong m_bytesTotal = 0;
    double m_bytesPerSecond = 0.0;
    int m_etaSeconds = -1;
    QString m_currentFile;
    QElapsedTimer m_progressClock;
    seabass::domain::TransferEstimate m_estimate{seabass::domain::TransferEstimate::readCostPerFile};
    bool m_waiting = false;
    double m_progressFraction = -1.0;
    // Looks at the estimate again once a second while the transfer runs, so
    // a stick that stands still shows "waiting" (#565).
    seabass::gui::TransferKeepAlive m_keepAlive{[this]() { keepEstimateAlive(); }};
    QVariantMap m_lastBackup;
    QVariantMap m_sinceLastBackup;
    QVariantMap m_deadSpace;
    QString m_blockedBy;
    bool m_stickReadOnly = false;
    QString m_errorMessage;
    QString m_statusMessage;
    // What actionFeedback said last, for outcome().
    QString m_lastFeedback;
    // Of the last run's outcome: the files it could not read (outcome()).
    int m_lastUnread = 0;
    static QString outcomeKind(const QString &activity, const application::BackupStickOutcome &outcome);
    application::CancellationToken m_cancel;
    std::unique_ptr<application::PendingBackup> m_pending;
    QFutureWatcher<std::shared_ptr<RunResult>> m_runWatcher;

    // The preview being read, under docs/async-requests.md: every
    // refresh() is a fresh one that supersedes it, so a preview taken
    // before a backup can no longer land after the backup's own refresh
    // (that refresh used to be dropped while the old preview ran), and
    // leaving does not wait for it. Last, so it is destroyed first.
    AsyncRequest<std::shared_ptr<PreviewResult>> m_preview{this, [this]() { emit busyChanged(); }};
};

}  // namespace seabass::gui
