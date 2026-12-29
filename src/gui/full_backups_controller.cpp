// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "full_backups_controller.hpp"
#include "gui/backup_status_map.hpp"

#include <QDateTime>
#include <QDesktopServices>
#include <QFileInfo>
#include <QThreadPool>
#include <QUrl>

#include "gui/async_request.hpp"
#include "gui/backup_changelog_text.hpp"  // humanBytes, shared with the changelog renderer
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <exception>
#include <filesystem>
#include <string>
#include <utility>

#include "gui/future_result.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/local/browsed_backup_root.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;

namespace
{

// One spelling per archive, so a path from the folder listing and one
// from a browsed library's marker compare equal.
QString canonical(const QString &path)
{
    if (path.isEmpty()) {
        return {};
    }
    return pathToQString(infrastructure::local::canonicalOrAbsolute(pathFromQString(path)));
}

// Deletes the backup at `listedPath` while it is still the file `stamp` was
// taken of: the person agreed to that one, and a backup finished under its
// name since may be a good one (#659).
application::DeleteStickBackupResult removeListed(const QString &listedPath, const QString &stamp)
{
    const fs::path archive = pathFromQString(listedPath);
    return application::ManageStickBackups::remove(archive, [&] {
        return !stamp.isEmpty() && application::RestoreStickBackup::fileStamp(archive) == stamp.toStdString();
    });
}

}  // namespace

FullBackupsController::FullBackupsController(QObject *parent) : QObject(parent)
{
    connect(&m_listWatcher, &QFutureWatcher<QVariantList>::finished, this, &FullBackupsController::onListFinished);
    connect(&m_deleteWatcher, &QFutureWatcher<application::DeleteStickBackupResult>::finished, this,
            &FullBackupsController::onDeleteFinished);
    connect(&m_vacuumWatcher, &QFutureWatcher<application::VacuumOutcome>::finished, this,
            &FullBackupsController::onVacuumFinished);
}

FullBackupsController::~FullBackupsController()
{
    // Not the listing: it only reads the folder and captures nothing of
    // this object, so it can run out on its own with its result unused.
    // Waiting for it froze the window when the page was left mid-listing
    // on a slow disk. A delete and a vacuum are awaited -- Back is off
    // while they run, so this only matters when the window closes. A
    // vacuum is cancelled first: it stops part-way through a database
    // (SQLite's VACUUM INTO is interrupted), removes its own temporary
    // copy and working folder and leaves the backup as it was, so the wait
    // is for that, not for the rest of a run that can take minutes.
    m_vacuumCancel.cancel();
    awaitQuietly(m_deleteWatcher);
    awaitQuietly(m_vacuumWatcher);
    // Deletes asked for behind it were accepted, and accepted work does
    // not vanish with the page: they are done now, in the background,
    // one after the other as they would have been. Each takes the
    // archive's own write lock, so nothing else is writing it meanwhile;
    // one open for browsing is still left alone, as deleteBackup() would.
    QList<QueuedDelete> queued;
    for (const QueuedDelete &asked : std::as_const(m_deleteQueue)) {
        if (!isOpen(asked.listedPath)) {
            queued << asked;
        }
    }
    if (!queued.isEmpty()) {
        // Nobody is left to show the outcome, so it goes to the log, one
        // line per backup, and one that fails (busy, gone, unreadable, or
        // throwing) does not stop the others. The other views read the
        // folder again when they are next shown (the backup advisor's
        // reassessAll()), so none of them is left listing a deleted one.
        QThreadPool::globalInstance()->start([queued]() {
            for (const auto &[path, stamp] : queued) {
                try {
                    const auto result = removeListed(path, stamp);
                    if (result.status == application::DeleteStickBackupResult::Status::Deleted) {
                        qInfo("Deleted the backup %s, asked for before its page closed.", qUtf8Printable(path));
                    } else {
                        qWarning("Could not delete the backup %s, asked for before its page closed: %s",
                                 qUtf8Printable(path), result.message.c_str());
                    }
                } catch (const std::exception &e) {
                    qWarning("Could not delete the backup %s, asked for before its page closed: %s",
                             qUtf8Printable(path), e.what());
                } catch (...) {
                    qWarning("Could not delete the backup %s, asked for before its page closed.",
                             qUtf8Printable(path));
                }
            }
        });
    }
}

void FullBackupsController::setBackupDirectory(const QString &directory)
{
    if (m_backupDirectory == directory) {
        return;
    }
    m_backupDirectory = directory;
    emit backupDirectoryChanged();
    refresh();
}

void FullBackupsController::setCurrentArchivePath(const QString &path)
{
    const QString cleaned = canonical(path);
    if (m_currentArchivePath == cleaned) {
        return;
    }
    m_currentArchivePath = cleaned;
    emit currentArchivePathChanged();
    refresh();
}

void FullBackupsController::setOpenArchivePaths(const QStringList &paths)
{
    QStringList cleaned;
    for (const QString &path : paths) {
        if (!path.isEmpty()) {
            cleaned.push_back(canonical(path));
        }
    }
    if (m_openArchivePaths == cleaned) {
        return;
    }
    m_openArchivePaths = cleaned;
    emit openArchivePathsChanged();
}

void FullBackupsController::refresh()
{
    // Nothing to list until there is a folder -- and the page hands over the
    // current archive before the folder, so listing here would read an empty
    // folder and then the real one straight after.
    if (m_backupDirectory.isEmpty()) {
        return;
    }
    if (m_listing) {
        // The folder or the current stick changed mid-listing: list again
        // once this one lands rather than showing a stale answer.
        m_refreshAgain = true;
        return;
    }
    const fs::path directory = pathFromQString(m_backupDirectory);
    const fs::path current = pathFromQString(m_currentArchivePath);
    // A read: its own thread, not the writes' pool (see runRead()).
    m_listWatcher.setFuture(runRead([directory, current]() {
        QVariantList backups;
        for (const application::ManagedStickBackup &backup : application::ManageStickBackups::list(directory, current)) {
            const application::StickBackupDescription &d = backup.description;
            QVariantMap map;
            map["archivePath"] = canonical(pathToQString(d.archivePath));
            // As listed, a link not resolved: what names the row, and what
            // a vacuum or a delete is handed, so it sees the link and
            // refuses (refusalFor in archive_refusal.hpp).
            map["listedPath"] = pathToQString(d.archivePath);
            map["stamp"] = QString::fromStdString(d.fileStamp);
            map["fileName"] = pathToQString(d.archivePath.filename());
            map["error"] = QString::fromStdString(d.error);
            map["newerVersion"] = d.newerVersion;
            map["label"] = QString::fromStdString(d.stickLabel);
            map["identifier"] = QString::fromStdString(d.stickIdentifier);
            setBackupStatus(map, d.status, d.wholeLibraryFrom, d.librariesHeld);
            map["createdAt"] = d.createdAtUnix > 0 ? QDateTime::fromSecsSinceEpoch(d.createdAtUnix).toString(Qt::ISODate)
                                                   : QString();
            map["bytes"] = static_cast<qlonglong>(d.archiveBytes);
            map["entries"] = static_cast<qlonglong>(d.entries);
            map["trackCount"] = backup.trackCount ? static_cast<qlonglong>(*backup.trackCount) : -1;
            map["playlistCount"] = backup.playlistCount ? static_cast<qlonglong>(*backup.playlistCount) : -1;
            map["isCurrentStick"] = backup.isCurrentStick;
            map["sourceReadOnly"] = d.sourceReadOnly;
            map["name"] = QString::fromStdString(d.userName);
            map["vacuumReclaimableBytes"] = static_cast<qlonglong>(backup.vacuumReclaimableBytes);
            map["vacuumSuggested"] = backup.vacuumSuggested;
            map["vacuumRefusal"] = QString::fromStdString(d.vacuumRefusal);
            map["deleteRefusal"] = QString::fromStdString(backup.deleteRefusal);
            if (!d.error.empty()) {
                // describe() leaves the size unset for an unreadable file;
                // it still takes up space, and that is worth saying.
                map["bytes"] = static_cast<qlonglong>(QFileInfo(pathToQString(d.archivePath)).size());
            }
            backups.push_back(map);
        }
        return backups;
    }));
    m_listing = true;
    emit busyChanged();
}

void FullBackupsController::onListFinished()
{
    QString thrown;
    m_backups = takeResult(m_listWatcher, &thrown);
    m_totalBytes = 0;
    for (const QVariant &backup : std::as_const(m_backups)) {
        m_totalBytes += backup.toMap().value(QStringLiteral("bytes")).toLongLong();
    }
    if (!thrown.isEmpty()) {
        setMessages(QStringLiteral("Could not list the backup folder: ") + thrown, m_statusMessage);
    }
    m_listing = false;
    emit backupsChanged();
    emit busyChanged();
    if (m_refreshAgain) {
        m_refreshAgain = false;
        refresh();
    }
}

void FullBackupsController::openChangelog(const QString &archivePath)
{
    if (archivePath.isEmpty()) {
        return;
    }
    QString error;
    const QString path = writeChangelogFile(pathFromQString(canonical(archivePath)), &error);
    if (path.isEmpty()) {
        // setMessages is this page's only way to speak; an error here is
        // never fatal, so it reads as a note rather than a failure state.
        setMessages(error, {});
        return;
    }
    QDesktopServices::openUrl(QUrl::fromLocalFile(path));
}

void FullBackupsController::deleteBackup(const QString &listedPath, const QString &stamp)
{
    // The path as listed, never resolved: a delete handed the file a link
    // points to would delete that.
    if (listedPath.isEmpty()) {
        return;
    }
    if (deleting()) {
        const auto queued = std::find_if(m_deleteQueue.begin(), m_deleteQueue.end(),
                                         [&](const QueuedDelete &asked) { return asked.listedPath == listedPath; });
        if (queued != m_deleteQueue.end()) {
            queued->stamp = stamp;
        } else if (listedPath != m_deletingPath) {
            m_deleteQueue << QueuedDelete{listedPath, stamp};
        }
        return;
    }
    if (isOpen(listedPath)) {
        setMessages(QStringLiteral("%1 is open for browsing. Close it on the Home page first.")
                        .arg(QFileInfo(listedPath).fileName()),
                    {});
        return;
    }
    setMessages({}, {});
    m_deletingPath = listedPath;
    m_deleteWatcher.setFuture(QtConcurrent::run([listedPath, stamp]() { return removeListed(listedPath, stamp); }));
    emit busyChanged();
}

void FullBackupsController::onDeleteFinished()
{
    QString thrown;
    const application::DeleteStickBackupResult result = takeResult(m_deleteWatcher, &thrown);
    const QString path = m_deletingPath;
    m_deletingPath.clear();
    if (!thrown.isEmpty()) {
        setMessages(QStringLiteral("Could not delete the backup: ") + thrown, {});
    } else if (result.status == application::DeleteStickBackupResult::Status::Deleted) {
        // A deleted backup can still carry a note: a leftover beside it
        // that stayed, said with why and what to do.
        QString deleted = QStringLiteral("Deleted %1.").arg(QFileInfo(path).fileName());
        if (!result.message.empty()) {
            deleted += QLatin1Char(' ') + QString::fromStdString(result.message);
        }
        setMessages({}, deleted);
        emit backupDeleted(canonical(path));
    } else {
        setMessages(QString::fromStdString(result.message), {});
    }
    emit busyChanged();
    refresh();
    // One refused (open for browsing) must not strand the rest.
    while (!m_deleteQueue.isEmpty() && !deleting()) {
        const QueuedDelete next = m_deleteQueue.takeFirst();
        deleteBackup(next.listedPath, next.stamp);
    }
}

void FullBackupsController::vacuumBackup(const QString &listedPath)
{
    if (listedPath.isEmpty() || vacuuming()) {
        return;
    }
    if (isOpen(listedPath)) {
        setMessages(QStringLiteral("%1 is open for browsing. Close it on the Home page first.")
                        .arg(QFileInfo(listedPath).fileName()),
                    {});
        return;
    }
    // Matched on the path as listed: a backup and a link to it are two
    // rows with one resolved path.
    for (const QVariant &row : std::as_const(m_backups)) {
        const QVariantMap backup = row.toMap();
        if (backup.value(QStringLiteral("listedPath")).toString() == listedPath) {
            const QString refusal = backup.value(QStringLiteral("vacuumRefusal")).toString();
            if (!refusal.isEmpty()) {
                setMessages({}, refusal);
                return;
            }
            break;
        }
    }
    setMessages({}, {});
    m_vacuumingPath = listedPath;
    const fs::path archive = pathFromQString(listedPath);
    m_vacuumCancel = application::CancellationToken();
    m_vacuumWatcher.setFuture(QtConcurrent::run([archive, cancel = m_vacuumCancel]() {
        application::VacuumStickBackupOptions options;
        options.archivePath = archive;
        options.cancel = cancel;
        return application::VacuumStickBackup::execute(options);
    }));
    emit busyChanged();
}

void FullBackupsController::onVacuumFinished()
{
    QString thrown;
    const application::VacuumOutcome result = takeResult(m_vacuumWatcher, &thrown);
    const QString path = m_vacuumingPath;
    m_vacuumingPath.clear();
    if (!thrown.isEmpty()) {
        setMessages(QStringLiteral("Could not vacuum the backup: ") + thrown, {});
    } else if (result.status == application::VacuumOutcome::Status::Vacuumed) {
        // A -wal folded into the main file can leave the archive the same
        // size or bigger; that is nothing reclaimed, not a negative number.
        QString said = result.reclaimedBytes == 0
            ? QStringLiteral("Vacuumed %1. Nothing reclaimed.").arg(QFileInfo(path).fileName())
            : QStringLiteral("Vacuumed %1. %2 reclaimed.").arg(QFileInfo(path).fileName(), humanBytes(result.reclaimedBytes));
        if (!result.message.empty()) {
            said += QLatin1Char(' ') + QString::fromStdString(result.message);
        }
        setMessages({}, said);
        emit backupVacuumed(canonical(path));
    } else if (result.status == application::VacuumOutcome::Status::NothingToReclaim) {
        setMessages({}, QStringLiteral("Nothing to reclaim in %1.").arg(QFileInfo(path).fileName()));
    } else if (result.status == application::VacuumOutcome::Status::Refused) {
        setMessages({}, QString::fromStdString(result.message));
    } else if (result.status == application::VacuumOutcome::Status::Cancelled) {
        setMessages({}, QStringLiteral("Vacuum of %1 stopped. The backup is as it was.").arg(QFileInfo(path).fileName()));
    } else {
        setMessages(QString::fromStdString(result.message), {});
    }
    emit busyChanged();
    refresh();
}

QString FullBackupsController::browsedArchiveFor(const QString &libraryRoot) const
{
    if (libraryRoot.isEmpty()) {
        return {};
    }
    const auto archive = infrastructure::local::browsedBackupArchive(pathFromQString(libraryRoot));
    return archive ? canonical(pathToQString(*archive)) : QString();
}

bool FullBackupsController::isOpen(const QString &archivePath) const
{
    return !archivePath.isEmpty() && m_openArchivePaths.contains(canonical(archivePath));
}

void FullBackupsController::setMessages(const QString &error, const QString &status)
{
    if (m_errorMessage == error && m_statusMessage == status) {
        return;
    }
    m_errorMessage = error;
    m_statusMessage = status;
    emit messagesChanged();
}

}  // namespace seabass::gui
