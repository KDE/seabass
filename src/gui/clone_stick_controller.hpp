// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <optional>
#include <QElapsedTimer>
#include <QFutureWatcher>
#include <QObject>
#include <QQmlEngine>
#include <QString>
#include <QVariantMap>

#include <functional>
#include <memory>

#include "gui/async_request.hpp"
#include "gui/transfer_keep_alive.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/stick_identity.hpp"
#include "application/use_cases/clone_stick.hpp"
#include "domain/transfer_estimate.hpp"
#include "gui/edit/direct_write_hold.hpp"
#include "gui/edit/pulled_task_rerun.hpp"
#include "infrastructure/system/stick_hardware_info.hpp"

namespace seabass::gui
{

// Wraps application::CloneStick for CloneStickPage.qml -- "Create Backup
// USB Stick from X" onto an empty stick, and "Update this stick from X"
// onto a stick that already holds an older copy of the same library.
// Two stages on one worker: the source's incremental full backup into
// its own archive, then a restore of that archive onto the target.
//
// Untyped `controller` property on the page side, so tst_CloneStickPage
// .qml can stand in a plain JS object for all of this.
class CloneStickController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QString sourceLabel READ sourceLabel NOTIFY configuredChanged)
    Q_PROPERTY(QString sourceRoot READ sourceRoot NOTIFY configuredChanged)
    Q_PROPERTY(QString targetLabel READ targetLabel NOTIFY configuredChanged)
    Q_PROPERTY(QString targetRoot READ targetRoot NOTIFY configuredChanged)
    Q_PROPERTY(QString archivePath READ archivePath NOTIFY configuredChanged)
    // What the run would do (see CloneStickPreview): error, ready,
    // archiveExists, archiveCurrent, added, changed, removed,
    // databaseChanged, bytesToRead, sourceBytes, backupFreeBytes,
    // enoughBackupSpace, bytesToTarget, targetFreeBytes,
    // enoughTargetSpace, targetHasEngineLibrary, restoreKnown,
    // restoreFilesToWrite, restoreExtras.
    Q_PROPERTY(QVariantMap preview READ preview NOTIFY previewChanged)
    // "" or the name of the DJ software that blocks a run right now.
    Q_PROPERTY(QString blockedBy READ blockedBy NOTIFY previewChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(bool previewing READ previewing NOTIFY busyChanged)
    Q_PROPERTY(bool cloning READ cloning NOTIFY busyChanged)
    // "", "backup" or "restore"; `phase` is the stage's own phase name
    // (scanning / reading / database / writing / verifying, then
    // analyzing / writing / removing / checking).
    Q_PROPERTY(QString stage READ stage NOTIFY progressChanged)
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
    // The last run's report: status, message, backupStatus, backupSkipped,
    // backupBytesRead, restoreStarted, and -- when the restore step ran --
    // the same keys RestoreStickBackupController's result has.
    Q_PROPERTY(QVariantMap result READ result NOTIFY resultChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorMessageChanged)
    Q_PROPERTY(QString statusMessage READ statusMessage NOTIFY statusMessageChanged)
    // The copy had written when a stick was pulled, and that very stick is
    // back and checked clean: the page offers "Carry on" (#232, class B).
    Q_PROPERTY(bool canCarryOn READ canCarryOn NOTIFY carryOnChanged)

public:
    explicit CloneStickController(QObject *parent = nullptr);
    // Tests: as StickBackupController::setStickReaderForTesting, for the
    // source stick.
    using StickReader = std::function<infrastructure::system::StickHardwareInfo(const QString &stickRoot)>;
    static void setStickReaderForTesting(StickReader reader);
    PulledTaskRerun &rerunForTesting() { return m_rerun; }
    // Whether a pull heard only just after a run that wrote nothing still
    // counts as having stopped it: when the backup step broke off, not after
    // a refusal or a database left out for a reason of its own.
    static bool pullHeardLateCounts(application::CloneStickOutcome::Status status,
                                    application::BackupOutcomeStatus backupStatus);
    ~CloneStickController() override;

    QString sourceLabel() const { return m_sourceLabel; }
    QString sourceRoot() const { return m_sourceRoot; }
    QString targetLabel() const { return m_targetLabel; }
    QString targetRoot() const { return m_targetRoot; }
    QString archivePath() const { return m_shownArchivePath; }
    QVariantMap preview() const { return m_preview; }
    QString blockedBy() const { return m_blockedBy; }
    bool busy() const { return m_previewRequest.busy() || m_cloning; }
    bool previewing() const { return m_previewRequest.busy(); }
    bool cloning() const { return m_cloning; }
    QString stage() const { return m_stage; }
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

    // sourceRekordboxPath / sourceEnginePath are the source stick's
    // PIONEER/ and Engine Library/ folders (either may be empty); the
    // source root is their parent. The archive is the source's own, in
    // backupDirectory (AppSettingsController::stickBackupDirectory).
    // Triggers refresh().
    Q_INVOKABLE void configure(const QString &sourceLabel, const QString &sourceRekordboxPath,
                               const QString &sourceEnginePath, const QString &targetMountPoint,
                               const QString &targetLabel, const QString &backupDirectory);
    // Recomputes the preview (background).
    Q_INVOKABLE void refresh();
    // Asks first (halfRestoredSource) when a restore did not finish on the
    // source: its backup step would update the source's backup from the
    // half-restored stick, and the target would get the half library (#232).
    Q_INVOKABLE void start(bool exact);
    // The confirmation opens: what it says would be removed is what the next
    // start() removes at most, whatever is counted by the time it is
    // answered (#631). The target is the one configured, as ever.
    Q_INVOKABLE void confirming() { m_extrasInDialog = m_previewExtras; }
    // The answer "Copy Anyway": starts and does not ask again for this
    // source until the page is configured anew.
    Q_INVOKABLE void startAnyway(bool exact);
    Q_INVOKABLE void cancel();
    Q_INVOKABLE void retryLockedAction() { m_writeHold.retryLockedAction(); }
    // Drops the last run's report and messages (the page's "Start Over").
    Q_INVOKABLE void clearResult();
    // "Carry on": previews again from a fresh read; nothing is copied
    // until the user presses Clone again.
    Q_INVOKABLE void carryOn();
    bool canCarryOn() const;

signals:
    void carryOnChanged();
    void configuredChanged();
    void previewChanged();
    void busyChanged();
    void progressChanged();
    void resultChanged();
    // Another instance is editing the source or the target stick's
    // library; nothing was started.
    void lockRefused(const QVariantMap &holder, const QString &libraryId);
    void errorMessageChanged();
    void statusMessageChanged();
    void actionFeedback(const QString &message, bool isError);
    // start() found a note that a restore did not finish on the source.
    // info: unknown (the note could not be read), backupName, sameBackup
    // (the restore came from the backup this copy would update).
    void halfRestoredSource(const QVariantMap &info);
    // The target stick was written to, so anything that read it before
    // is now wrong. Same reason as the restore page's: invalidating the
    // catalog cache stops the stale answer being reused, but nothing
    // re-reads until asked, and Home only reads on detect().
    void stickContentsChanged(const QString &targetRoot);

private:
    struct PreviewResult;
    struct RunResult;

    application::CloneStickOptions baseOptions() const;
    void refreshPreview(bool restart);
    void onPreviewFinished(const std::shared_ptr<PreviewResult> &result, const QString &thrown);
    void onRunFinished();
    void applyProgress(const application::CloneProgress &progress);
    void keepEstimateAlive();
    void resetProgress();
    void setErrorMessage(const QString &message);
    void setStatusMessage(const QString &message);

    QString m_sourceLabel;
    QString m_sourceRoot;
    QString m_sourceRekordboxPath;
    QString m_sourceEnginePath;
    QString m_targetLabel;
    QString m_targetRoot;
    QString m_sourceIdAtRead;  // strongStickIdentityAt of each root when configured
    QString m_targetIdAtRead;
    // All that was known of the target when it was picked: its USB serial
    // too, for an exact copy of it in its place (#626).
    application::StickIdentity m_target;
    DirectWriteHold m_writeHold;
    // The source's strong id once "Copy Anyway" was answered for it.
    QString m_halfRestoredConfirmedFor;
    bool askIfHalfRestored();
    // While the copy runs: a restore that would read the source's backup,
    // write to the source or read a backup lying on it waits for the copy
    // (EditSessionRegistry::holdCopyFrom, #342).
    std::shared_ptr<void> m_copyFrom;
    // A copy stopped by a pulled stick before it wrote anything starts
    // again once that stick is back (#232).
    PulledTaskRerun m_rerun;
    bool m_lastExact = false;
    // Where the backup folder was at the last start(): which stick takes the archive.
    bool m_archiveOnSource = false;
    bool m_archiveOnTarget = false;
    QString m_archivePath;  // <label>.zip
    // The one the last preview found a clone would update: that, or this
    // stick's backup under another name.
    QString m_shownArchivePath;
    QVariantMap m_preview;
    // What an exact copy would remove as the page shows its number, and as
    // it was when the copy that runs, or ran last, was confirmed (#631).
    application::RestoreExtras m_previewExtras;
    std::optional<application::RestoreExtras> m_extrasInDialog;
    application::RestoreExtras m_confirmedExtras;
    QString m_blockedBy;
    bool m_cloning = false;
    QString m_stage;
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
    QVariantMap m_result;
    QString m_errorMessage;
    bool m_previewAfterRun = false;  // the preview being read is the one a run ends with
    QString m_statusMessage;
    application::CancellationToken m_cancel;
    QFutureWatcher<std::shared_ptr<RunResult>> m_runWatcher;

    // The preview being read, under docs/async-requests.md: a refresh()
    // supersedes it rather than queueing behind it, and leaving does not
    // wait for it (it takes no token, and waiting froze the window).
    // Last, so it is destroyed first.
    AsyncRequest<std::shared_ptr<PreviewResult>> m_previewRequest{this, [this]() { emit busyChanged(); }};
};

}  // namespace seabass::gui
