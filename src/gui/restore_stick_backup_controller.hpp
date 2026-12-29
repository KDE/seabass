// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QElapsedTimer>
#include <QFutureWatcher>
#include <QObject>
#include <QQmlEngine>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

#include <memory>
#include <optional>

#include "gui/async_request.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/stick_identity.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "gui/edit/direct_write_hold.hpp"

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
    Q_PROPERTY(qlonglong filesDone READ filesDone NOTIFY progressChanged)
    Q_PROPERTY(qlonglong filesTotal READ filesTotal NOTIFY progressChanged)
    Q_PROPERTY(qlonglong bytesDone READ bytesDone NOTIFY progressChanged)
    Q_PROPERTY(qlonglong bytesTotal READ bytesTotal NOTIFY progressChanged)
    Q_PROPERTY(double bytesPerSecond READ bytesPerSecond NOTIFY progressChanged)
    Q_PROPERTY(int etaSeconds READ etaSeconds NOTIFY progressChanged)  // -1: unknown yet
    Q_PROPERTY(QString currentFile READ currentFile NOTIFY progressChanged)
    Q_PROPERTY(QVariantMap result READ result NOTIFY resultChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorMessageChanged)
    Q_PROPERTY(QString statusMessage READ statusMessage NOTIFY statusMessageChanged)

public:
    explicit RestoreStickBackupController(QObject *parent = nullptr);
    ~RestoreStickBackupController() override;

    QVariantList disks() const { return m_disks; }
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
    bool analyzing() const { return m_analyze.busy(); }
    bool mounting() const { return m_mounting; }
    QString phase() const { return m_phase; }
    qlonglong filesDone() const { return m_filesDone; }
    qlonglong filesTotal() const { return m_filesTotal; }
    qlonglong bytesDone() const { return m_bytesDone; }
    qlonglong bytesTotal() const { return m_bytesTotal; }
    double bytesPerSecond() const { return m_bytesPerSecond; }
    int etaSeconds() const { return m_etaSeconds; }
    QString currentFile() const { return m_currentFile; }
    QVariantMap result() const { return m_result; }
    QString errorMessage() const { return m_errorMessage; }
    QString statusMessage() const { return m_statusMessage; }

    // Re-enumerates removable drives (synchronous, cheap).
    Q_INVOKABLE void refresh();
    // Reads the archive's manifest (background) and, when `targetRoot` is
    // a directory, what restoring onto it would do.
    Q_INVOKABLE void analyze(const QString &targetRoot);
    Q_INVOKABLE void restore(const QString &targetRoot, bool exact);
    // The confirmation opens: what it says of the drive now is what the next
    // restore() goes by, whatever is at that place, or counted there, by the
    // time it is answered (#631).
    Q_INVOKABLE void confirming();
    Q_INVOKABLE void cancel();
    Q_INVOKABLE void retryLockedAction() { m_writeHold.retryLockedAction(); }
    // Drops the last restore's report and messages (the page's "Start Over").
    Q_INVOKABLE void clearResult();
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

    // A finished restore's summary into result, the status or error line
    // and actionFeedback. onRestoreFinished() hands it every summary that
    // got past the refusals; public so a test can hand it one directly.
    void applySummary(const application::RestoreSummary &summary);

signals:
    void disksChanged();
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
    void statusMessageChanged();
    void actionFeedback(const QString &message, bool isError);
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

private:
    struct AnalyzeResult;
    struct RestoreResult;
    struct MountResult;

    void onAnalyzeFinished(const std::shared_ptr<AnalyzeResult> &result, const QString &thrown);
    void onRestoreFinished();
    void onListFinished();
    void onMountFinished();
    void applyProgress(const application::RestoreProgress &progress);
    void setErrorMessage(const QString &message);
    void setStatusMessage(const QString &message);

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
    bool m_mounting = false;
    QString m_phase;
    qlonglong m_filesDone = 0;
    qlonglong m_filesTotal = 0;
    qlonglong m_bytesDone = 0;
    qlonglong m_bytesTotal = 0;
    double m_bytesPerSecond = 0.0;
    int m_etaSeconds = -1;
    QElapsedTimer m_progressClock;
    qint64 m_lastProgressMs = 0;
    qlonglong m_lastProgressBytes = 0;
    QString m_currentFile;
    QString m_errorMessage;
    QString m_statusMessage;
    // An analyze() requested while one is running; re-run when it ends
    // rather than dropped (the archive or drive changed under it).
    application::CancellationToken m_cancel;
    QFutureWatcher<std::shared_ptr<RestoreResult>> m_restoreWatcher;
    QFutureWatcher<QVariantList> m_listWatcher;
    bool m_listing = false;
    // A refresh asked for while a listing ran: one more pass once it lands.
    bool m_refreshAgain = false;
    QFutureWatcher<std::shared_ptr<MountResult>> m_mountWatcher;

    // The archive (and drive) being analyzed, under docs/async-requests.md:
    // another archive or drive supersedes it, choosing another archive
    // ends it, and leaving does not wait for it (a preview takes no token,
    // and waiting froze the window). Last, so it is destroyed first.
    AsyncRequest<std::shared_ptr<AnalyzeResult>> m_analyze{this, [this]() { emit busyChanged(); }};
};

}  // namespace seabass::gui
