// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QElapsedTimer>
#include <QFutureWatcher>
#include <QObject>
#include <QQmlEngine>
#include <QString>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>

#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#include "gui/async_request.hpp"
#include "gui/transfer_keep_alive.hpp"
#include "gui/latest_answer.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/ports/removable_media_locator.hpp"
#include "application/ports/removable_media_monitor.hpp"
#include "application/stick_identity.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "domain/transfer_estimate.hpp"
#include "gui/edit/direct_write_hold.hpp"
#include "gui/edit/pulled_task_rerun.hpp"
#include "gui/edit/unfinished_restores.hpp"

namespace seabass::gui
{

// Wraps application::RestoreStickBackup for RestoreStickBackupPage.qml --
// the top-level "Restore a Stick Backup" flow (pick a backup file, pick a
// mounted drive, see what will happen, confirm). `disks` is a plain
// QVariantList like FormatUsbController's, for the same testability
// reason; a drive is a valid target only when mounted with a filesystem.
class RestoreStickBackupController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QVariantList disks READ disks NOTIFY disksChanged)
    // True until the first walk of the drives has answered.
    Q_PROPERTY(bool listing READ listing NOTIFY listingChanged)
    Q_PROPERTY(QString archivePath READ archivePath WRITE setArchivePath NOTIFY archivePathChanged)
    Q_PROPERTY(QString defaultBackupDirectory READ defaultBackupDirectory WRITE setDefaultBackupDirectory NOTIFY
                   defaultBackupDirectoryChanged)
    // Every backup Seabass finds in defaultBackupDirectory, newest first
    // (see RestoreStickBackup::describeAll); each a map with archivePath,
    // fileName, label, identifier, status, createdAt, entries, bytes and
    // error (non-empty when the file could not be read as a backup).
    Q_PROPERTY(QVariantList knownBackups READ knownBackups NOTIFY knownBackupsChanged)
    Q_PROPERTY(bool listingBackups READ listingBackups NOTIFY knownBackupsChanged)
    Q_PROPERTY(QVariantMap archiveInfo READ archiveInfo NOTIFY archiveInfoChanged)
    Q_PROPERTY(QVariantMap preview READ preview NOTIFY previewChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(bool restoring READ restoring NOTIFY busyChanged)
    Q_PROPERTY(bool analyzing READ analyzing NOTIFY busyChanged)
    Q_PROPERTY(bool mounting READ mounting NOTIFY busyChanged)
    Q_PROPERTY(QString phase READ phase NOTIFY progressChanged)
    // The files that look unchanged are all read, because an earlier restore or
    // copy onto this drive was cut short (#604).
    Q_PROPERTY(bool comparesAfterACut READ comparesAfterACut NOTIFY progressChanged)
    // With it: that was a drive at this place, and nothing tells whether it
    // was this one.
    Q_PROPERTY(bool comparesForThePlace READ comparesForThePlace NOTIFY progressChanged)
    Q_PROPERTY(qlonglong filesDone READ filesDone NOTIFY progressChanged)
    Q_PROPERTY(qlonglong filesTotal READ filesTotal NOTIFY progressChanged)
    Q_PROPERTY(qlonglong bytesDone READ bytesDone NOTIFY progressChanged)
    Q_PROPERTY(qlonglong bytesTotal READ bytesTotal NOTIFY progressChanged)
    Q_PROPERTY(double bytesPerSecond READ bytesPerSecond NOTIFY progressChanged)
    Q_PROPERTY(int etaSeconds READ etaSeconds NOTIFY progressChanged)  // -1: unknown yet
    Q_PROPERTY(double progressFraction READ progressFraction NOTIFY progressChanged)  // share of the work done, -1 = not known: use the bytes
    Q_PROPERTY(bool waiting READ waiting NOTIFY progressChanged)  // nothing moved for a whole window
    Q_PROPERTY(QString currentFile READ currentFile NOTIFY progressChanged)
    Q_PROPERTY(QVariantMap result READ result NOTIFY resultChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorMessageChanged)
    // errorMessage says that the target did not answer: tryAgain() compares
    // it again.
    Q_PROPERTY(bool canTryAgain READ canTryAgain NOTIFY canTryAgainChanged)
    Q_PROPERTY(QString statusMessage READ statusMessage NOTIFY statusMessageChanged)
    // A restore cut off by a pull, its stick back and checked (#232):
    // carryOn() restores again onto it, reading every file.
    Q_PROPERTY(bool canCarryOn READ canCarryOn NOTIFY carryOnChanged)
    // What the check found on the stick when it came back, when Carry On
    // writes over it (damaged files); empty when it came back clean.
    Q_PROPERTY(QString carryOnAdvice READ carryOnAdvice NOTIFY carryOnChanged)
    // Where Carry On writes and how, for its row: "Onto E:\, Exact restore."
    Q_PROPERTY(QString carryOnSubject READ carryOnSubject NOTIFY carryOnChanged)
    // The restore stopped when its stick was pulled, and Seabass waits
    // for that stick to come back to offer Carry On.
    Q_PROPERTY(bool waitingForStick READ waitingForStick NOTIFY carryOnChanged)
    Q_PROPERTY(QString waitingText READ waitingText NOTIFY carryOnChanged)
    // Bumped whenever the record of unfinished restores changes, so a
    // binding on unfinishedRestoreFor() reads it again.
    Q_PROPERTY(int unfinishedRevision READ unfinishedRevision NOTIFY unfinishedRestoresChanged)

public:
    explicit RestoreStickBackupController(QObject *parent = nullptr);
    ~RestoreStickBackupController() override;
    // Tests: called for every progress step of a restore, on the worker
    // thread, with the run's token, as StickBackupController's backup
    // hook: a test holds a restore running there. Empty turns it off;
    // restore() takes a copy when it starts.
    using RestoreProgressHook = std::function<void(const application::RestoreProgress &, application::CancellationToken &)>;
    static void setRestoreProgressHookForTesting(RestoreProgressHook hook);

    // What a run that ended does to the stick's unfinished-restore record
    // (#232): removed when every file of the backup got there, put back as
    // it was when nothing was written, kept as ended with problems when the
    // run went to its end without placing every file, otherwise kept with
    // its stop time.
    struct RecordEnding
    {
        enum class Kind { Complete, NothingWritten, EndedWithProblems, Stopped };
        Kind kind = Kind::Stopped;
        qint64 filesMissed = 0;
    };
    static RecordEnding recordEndingFor(const application::RestoreSummary &summary);
    // Tests: run on the worker before Carry On looks for a player's
    // changes, as a slow stick would hold it; and the time that look gets.
    static void setPlayerCheckHookForTesting(std::function<void()> hook);
    // Tests: called where the target's numbers are read, on that thread; a
    // drive that does not answer blocks there. Set and used on the GUI thread.
    static void setTargetAskedHookForTesting(std::function<void()> hook);
    // Tests: stands in for the target's identifier, which a folder does not
    // have. Empty turns it off.
    static void setTargetIdentifierForTesting(std::function<QString(const QString &)> reader);
    void setPlayerCheckLimitForTesting(int milliseconds) { m_playerCheckLimit.setInterval(milliseconds); }

    QVariantList disks() const { return m_disks; }
    bool listing() const { return m_drivesListing; }
    QString archivePath() const { return m_archivePath; }
    void setArchivePath(const QString &path);
    QString defaultBackupDirectory() const { return m_defaultBackupDirectory; }
    void setDefaultBackupDirectory(const QString &directory);
    QVariantList knownBackups() const { return m_knownBackups; }
    // From refreshKnownBackups() until the result is handled, not while
    // the worker runs: an empty or missing folder lists before the start
    // is even announced, and isRunning() then said "not listing" over a
    // list that had not been replaced yet.
    bool listingBackups() const { return m_listing; }
    QVariantMap archiveInfo() const { return m_archiveInfo; }
    QVariantMap preview() const { return m_preview; }
    bool busy() const { return m_restoring || m_analyze.busy() || m_mounting; }
    bool restoring() const { return m_restoring; }
    // The drive the running (or last) restore writes to.
    QString restoreTarget() const { return m_restoreTarget; }
    bool analyzing() const { return m_analyze.busy(); }
    bool mounting() const { return m_mounting; }
    QString phase() const { return m_phase; }
    bool comparesAfterACut() const { return m_comparesAfterACut; }
    bool comparesForThePlace() const { return m_comparesAfterACut && m_comparesForThePlace; }
    qlonglong filesDone() const { return m_filesDone; }
    qlonglong filesTotal() const { return m_filesTotal; }
    qlonglong bytesDone() const { return m_bytesDone; }
    qlonglong bytesTotal() const { return m_bytesTotal; }
    double bytesPerSecond() const { return m_bytesPerSecond; }
    int etaSeconds() const { return m_etaSeconds; }
    double progressFraction() const { return m_progressFraction; }
    bool waiting() const { return m_waiting; }
    QString currentFile() const { return m_currentFile; }
    QVariantMap result() const { return m_result; }
    QString errorMessage() const { return m_errorMessage; }
    QString statusMessage() const { return m_statusMessage; }

    // Re-enumerates removable drives (synchronous, cheap).
    Q_INVOKABLE void refresh();
    // Reads the archive's manifest (background) and, when `targetRoot` is
    // a directory, what restoring onto it would do.
    Q_INVOKABLE void analyze(const QString &targetRoot);
    // checkEveryFile: read and compare every file that looks unchanged
    // (same size and time as in the backup), not only after read errors
    // on this stick (#407).
    Q_INVOKABLE void restore(const QString &targetRoot, bool exact, bool checkEveryFile = false);
    // The confirmation opens: what it says of the drive now is what the next
    // restore() goes by, whatever is at that place, or counted there, by the
    // time it is answered (#631).
    Q_INVOKABLE void confirming();
    // Why a restore of the chosen backup onto `targetRoot` may not start
    // now because a Clone or an Update copies from a stick it touches
    // (#342): the stick restored to, the stick the backup lies on, or the
    // stick it is a backup of, which the copy backs up first; or because a
    // save copies tracks from the stick restored to (holdSaveReadingFrom).
    // Empty when none runs. restore() refuses with it; the Restore button
    // says it.
    Q_INVOKABLE QString copyRefusal(const QString &targetRoot) const;
    Q_INVOKABLE void cancel();
    Q_INVOKABLE void retryLockedAction() { m_writeHold.retryLockedAction(); }
    // Drops the last restore's report and messages (the page's "Start Over").
    Q_INVOKABLE void clearResult();
    // Only compares, never writes.
    Q_INVOKABLE void tryAgain();
    bool canTryAgain() const { return !m_silentTarget.isEmpty(); }
    // Full path of the archive a stick with this label would have in the
    // default directory -- the per-stick page's shortcut.
    Q_INVOKABLE QString archivePathForLabel(const QString &label) const;
    // Re-reads defaultBackupDirectory (background); runs by itself whenever
    // that directory changes.
    Q_INVOKABLE void refreshKnownBackups();
    // Mounts a formatted-but-unmounted drive so it can become the target
    // (a stick fresh out of Format USB Stick is not remounted by the
    // formatter). Background; refreshes disks and emits driveMounted on
    // success.
    Q_INVOKABLE void mount(const QString &devicePath);

    // A restore whose stick was pulled never runs again by itself (#232):
    // once the very stick is back, Carry On is offered. carryOn() first
    // looks whether a player changed library files since the restore
    // stopped; if one did, playerChangedFiles() asks, and carryOnAnyway()
    // goes on. Then the same restore runs again with checkEveryFile, so
    // a file the pull cut short is written again.
    Q_INVOKABLE void carryOn();
    Q_INVOKABLE void carryOnAnyway();
    QString carryOnAdvice() const { return m_rerun.carryOnOffered() ? m_carryOnAdvice : QString(); }
    QString carryOnSubject() const;
    bool canCarryOn() const { return m_rerun.carryOnOffered() && !busy() && !m_checkingPlayerChanges; }
    bool waitingForStick() const { return m_rerun.waiting() && !m_rerun.carryOnOffered() && !busy(); }
    // What the page says while it waits: which stick went (the target or
    // the backup's), and whether the target is partly restored or was not
    // written to at all (delta review SHOULD 5).
    QString waitingText() const;
    // For StickJobs: a closed page offers nothing (as StickBackupController).
    bool rerunPending() const { return m_rerun.pending(); }
    bool rerunHeardAPull() const { return m_rerun.waiting() || m_rerun.carryOnOffered(); }
    void dropRerun();

    // The record of a restore onto the stick at `targetRoot` that did not
    // end complete (#232): found, backupName, archivePath, archiveFound,
    // archiveChanged (the file there now is not the one restored), exact,
    // startedUtc, stoppedUtc. {unknown: true} when the record could not be
    // read (set aside); empty when there is none or the stick has no
    // strong identity.
    Q_INVOKABLE QVariantMap unfinishedRestoreFor(const QString &targetRoot) const;
    // "Leave the stick as it is": forgets the record, so nothing warns any
    // more that the stick is only partly restored.
    Q_INVOKABLE void leaveStickAsItIs(const QString &targetRoot);
    int unfinishedRevision() const { return m_unfinishedRevision; }
    void setUnfinishedStoreForTesting(const QString &path) { m_unfinished = UnfinishedRestoreStore(path); }
    PulledTaskRerun &rerunForTesting() { return m_rerun; }

    // A finished restore's summary into result, the status or error line
    // and actionFeedback. onRestoreFinished() hands it every summary that
    // got past the refusals; public so a test can hand it one directly.
    void applySummary(const application::RestoreSummary &summary);

signals:
    void disksChanged();
    void listingChanged();
    void archivePathChanged();
    void defaultBackupDirectoryChanged();
    void knownBackupsChanged();
    void driveMounted(const QString &mountPoint);
    void archiveInfoChanged();
    // Another instance is editing the target stick's library, or the
    // library the archive came from; nothing was started.
    void lockRefused(const QVariantMap &holder, const QString &libraryId);
    void previewChanged();
    void busyChanged();
    void progressChanged();
    void resultChanged();
    void errorMessageChanged();
    void canTryAgainChanged();
    void statusMessageChanged();
    // `title` names a known situation for the popup ("The drive was
    // removed"); empty for the generic one.
    void actionFeedback(const QString &message, bool isError, const QString &title);
    // How a restore ended, for the bar a job shows on every page
    // (StickJobs, #342): `kind` is "done", "problems" (restored, with
    // findings the page lists), "cancelled" (what was restored is on the
    // drive), "cancelledUnflushed" (it may not all be),
    // "cancelledUntouched" (stopped before anything was written),
    // "removed" (the drive went once the restore had touched it),
    // "removedUnchanged" (it went while comparing, before anything was
    // written), "cancelledStillPartly" and "removedStillPartly" (the
    // same two, onto a stick an earlier restore left partly restored)
    // or "failed"; `message` the line the page says. `unread` is
    // always 0 (the shape of the backup controller's signal).
    void outcome(const QString &kind, const QString &message, int unread);
    // restore() found a different drive at targetRoot than the one
    // analyze() previewed -- swapped between preview and confirm. Nothing
    // was written; the drive that is there now has to be previewed first.
    void targetChangedSinceAnalysis(const QString &targetRoot);
    // An exact restore onto targetRoot wrote nothing, because files it would
    // have removed came there after their number was shown (#631). The
    // preview has the new number by now: ask again.
    void confirmAgain(const QString &targetRoot);
    // Bytes reached the stick, so whatever any other page read off it is
    // now wrong. The catalog cache is invalidated here, but invalidating
    // a cache only stops the old answer being handed out again -- nothing
    // re-reads until asked, so Home went on showing the library the stick
    // had before the restore. Emitted for anything short of Failed:
    // a cancelled or partly-failed restore has still written files.
    void stickContentsChanged(const QString &targetRoot);
    void carryOnChanged();
    void unfinishedRestoresChanged();
    // carryOn() found library files a player changed since the restore
    // stopped (paths relative to the stick): restoring again puts the
    // backup's over them. carryOnAnyway() goes on; doing nothing keeps
    // Carry On offered.
    void playerChangedFiles(const QStringList &files);

private:
    struct AnalyzeResult;
    struct RestoreResult;
    struct MountResult;

    void onAnalyzeFinished(const std::shared_ptr<AnalyzeResult> &result, const QString &thrown);
    void onRestoreFinished();
    void onListFinished();
    void onMountFinished();
    void applyProgress(const application::RestoreProgress &progress);
    void keepEstimateAlive();
    void setErrorMessage(const QString &message);
    void setStatusMessage(const QString &message);
    QString archiveStamp() const;
    // The label of the drive there in the page's list; none for a folder.
    std::optional<QString> labelInList(const QString &targetRoot) const;
    // What is said of the target that did not answer, with nothing begun.
    QString targetIsSilentText(const QString &targetRoot, bool saving) const;
    // Something of ours still goes to that stick: a save, an import, a backup.
    bool savingTo(const QString &targetRoot) const;
    void saySilent(const QString &targetRoot);
    // The words follow what is written there, and when that is done the
    // target is compared again.
    void onWritesChanged();
    bool listedAsSilent(const QString &targetRoot) const;
    // Which stick the target is, asked on the GUI thread and so not for long.
    // Unset: no answer, which has been said.
    std::optional<std::pair<QString, application::StickIdentity>> stickOrSaySilent(const QString &targetRoot);
    void startCarryOn();

    QString m_silentTarget;  // the one errorMessage is about, or empty
    bool m_silentWhileSaving = false;
    QVariantList m_disks;
    QString m_archivePath;
    QString m_defaultBackupDirectory;
    QVariantMap m_archiveInfo;
    QVariantMap m_preview;
    QVariantMap m_result;
    QVariantList m_knownBackups;
    bool m_restoring = false;
    QString m_restoreTarget;  // where the last restore() wrote, for cache invalidation
    // Which drive the current preview was worked out for: its mount point
    // and the identifier readStickHardwareInfo() gave it at the time.
    // restore() compares the drive it is about to write against these.
    QString m_analyzedTargetRoot;
    QString m_analyzedTargetIdentifier;
    // The same drive as the system tells sticks apart: asked for again by the
    // run itself, before it writes and before it removes (#626).
    application::StickIdentity m_analyzedTarget;
    // What an exact restore would remove from that drive, as the preview
    // counted it: what the person confirms (#631).
    application::RestoreExtras m_previewExtras;
    // Both, as the open confirmation says them (confirming()).
    struct Confirmed
    {
        QString identifier;
        application::StickIdentity target;
        application::RestoreExtras extras;
    };
    std::optional<Confirmed> m_confirmed;
    // The drive the next preview is followed by confirmAgain() for.
    QString m_confirmAgainFor;
    // What the last restore() was confirmed for, and its drive's label.
    Confirmed m_restoreConfirmed;
    QString m_restoreLabel;
    // The next preview of m_restoreTarget is compared with m_restoreConfirmed
    // and never takes that place: a stick put there since is not the one that
    // was confirmed (#631).
    bool m_keepFirstConfirmed = false;
    DirectWriteHold m_writeHold;
    // While a restore reads a backup whose library it does not hold (the
    // backup is not on that library's stick): a Clone or an Update from
    // that stick waits for it (EditSessionRegistry::holdArchiveRead).
    std::shared_ptr<void> m_archiveRead;
    bool m_mounting = false;
    QString m_phase;
    bool m_comparesAfterACut = false;
    bool m_comparesForThePlace = false;
    qlonglong m_filesDone = 0;
    qlonglong m_filesTotal = 0;
    qlonglong m_bytesDone = 0;
    qlonglong m_bytesTotal = 0;
    double m_bytesPerSecond = 0.0;
    int m_etaSeconds = -1;
    QElapsedTimer m_progressClock;
    seabass::domain::TransferEstimate m_estimate;
    bool m_waiting = false;
    double m_progressFraction = -1.0;
    // Looks at the estimate again once a second while the transfer runs, so
    // a stick that stands still shows "waiting" (#565).
    seabass::gui::TransferKeepAlive m_keepAlive{[this]() { keepEstimateAlive(); }};
    QString m_currentFile;
    QString m_errorMessage;
    QString m_statusMessage;
    // An analyze() requested while one is running; re-run when it ends
    // rather than dropped (the archive or drive changed under it).
    application::CancellationToken m_cancel;
    QFutureWatcher<std::shared_ptr<RestoreResult>> m_restoreWatcher;
    QFutureWatcher<QVariantList> m_listWatcher;
    // The walk of the drives, on its own thread (#285).
    void onDisks(std::vector<application::DetectedStick> &&found);
    void onDisksFailed(const QString &why);
    LatestAnswer<std::vector<application::DetectedStick>> m_disksAsk{
        this, AskKind::Pages, [this](std::vector<application::DetectedStick> &&found) { onDisks(std::move(found)); },
        [this](const QString &why) { onDisksFailed(why); }};
    QTimer m_debounceTimer;
    std::unique_ptr<application::RemovableMediaMonitor> m_monitor;
    // What the page says when the drives could not be listed, while it is the message shown.
    QString m_listError;
    // True until the first answer: the list is empty then because it was not asked for yet, not because
    // there are no drives (the page says it is looking).
    bool m_drivesListing = true;
    // The device a mount ended on, and the mount point it gave: told to the page once the list after it is in.
    std::optional<std::pair<QString, QString>> m_mountedDevice;
    bool m_listing = false;
    // A refresh asked for while a listing ran: one more pass once it lands.
    bool m_refreshAgain = false;
    QFutureWatcher<std::shared_ptr<MountResult>> m_mountWatcher;

    // #232: what a restore cut off by a pull needs to carry on.
    PulledTaskRerun m_rerun;
    bool m_lastExact = false;
    // The target's strong identity when the restore began: Carry On goes
    // only onto that very stick.
    QString m_lastTargetIdentity;
    // The record of unfinished restores (#232), and this stick's record
    // before the run began: put back when the run wrote nothing.
    UnfinishedRestoreStore m_unfinished;
    std::optional<UnfinishedRestore> m_recordBefore;
    bool m_recordNoted = false;
    int m_unfinishedRevision = 0;
    void noteRestoreBegins(const QString &targetRoot, bool carryOnRun);
    // After the run: removed when it ended complete, put back as it was
    // when it wrote nothing, otherwise kept with its stop time.
    void settleRestoreRecord(RecordEnding ending);
    // The archive the restore that stopped read ("path|size|mtime"), taken
    // when it began, before a pull could stop it (review MUST 5): another
    // or a changed archive takes the offer away. Carry On writes this
    // backup or nothing.
    QString m_archiveRestored;
    // True when the backup picked now is no longer m_archiveRestored;
    // sets the message saying so. False: the same, unchanged.
    bool refuseCarryOnForArchive();
    QString m_carryOnAdvice;
    // The target's library files at the start of the restore that stopped.
    std::vector<application::RestoreFileStamp> m_lastStamps;
    bool m_checkingPlayerChanges = false;
    QFutureWatcher<QStringList> m_playerCheckWatcher;
    // A stick that does not answer is asked about like a change.
    QTimer m_playerCheckLimit;
    // Set by startCarryOn() for the restore() it calls, and consumed there.
    bool m_carryOnAsked = false;
    // The run going now is a Carry On.
    bool m_runIsCarryOn = false;
    // The last run left the target partly restored: it wrote, or carried
    // on from a run that had. Not known (a throw) counts as written.
    bool m_targetLeftPartly = true;
    // Exact: what was on the stick and not in the backup when the restore
    // that stopped began (review MUST 2). Every Carry On of it removes no
    // more than these, however often it is pulled again; unset when that
    // run stopped before it looked, and then a Carry On removes nothing.
    std::optional<std::vector<std::string>> m_extrasAtStop;
    // Size and time of those of them that were files, from the same run: a
    // Carry On keeps one that changed since (delta review SHOULD 1).
    std::map<std::string, application::RestoreExtraStamp> m_extraStampsAtStop;

    // The archive (and drive) being analyzed, under docs/async-requests.md:
    // another archive or drive supersedes it, choosing another archive
    // ends it, and leaving does not wait for it (a preview takes no token,
    // and waiting froze the window). Last, so it is destroyed first.
    AsyncRequest<std::shared_ptr<AnalyzeResult>> m_analyze{this, [this]() { emit busyChanged(); }};
};

}  // namespace seabass::gui
