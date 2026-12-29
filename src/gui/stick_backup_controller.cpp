// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "stick_backup_controller.hpp"
#include "gui/backup_status_map.hpp"
#include "gui/sleep_inhibitor.hpp"

#include "domain/library_fingerprint.hpp"
#include "gui/library_fingerprint_reader.hpp"
#include "application/find_stick_archive.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "application/use_cases/archive_refusal.hpp"
#include "application/use_cases/archive_rewrite.hpp"
#include "application/use_cases/manage_stick_backups.hpp"
#include "gui/stick_backup_paths.hpp"
#include "gui/future_result.hpp"

#include <QDateTime>
#include <QDesktopServices>

#include "gui/backup_changelog_text.hpp"
#include <QDir>
#include <QFileInfo>
#include <QPointer>
#include <QStringList>
#include <QUrl>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <string>
#include <vector>
#include <optional>
#include <utility>

#include "gui/edit/archive_location.hpp"
#include "application/path_key.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/stick_trouble_notes.hpp"
#include "gui/edit/unfinished_restores.hpp"
#include "gui/stick_events.hpp"
#include "gui/unsupported_schema.hpp"
#include "gui/write_guard.hpp"
#include "infrastructure/backup/stick_write_lock.hpp"
#include "infrastructure/entry_holds_bytes.hpp"
#include "infrastructure/local/stick_performance_history.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/stick_backup/archive_compactor.hpp"
#include "infrastructure/stick_backup/archive_journal.hpp"
#include "infrastructure/stick_backup/backup_manifest.hpp"
#include "infrastructure/media/filesystem_health.hpp"
#include "infrastructure/system/rekordbox_process_detector.hpp"
#include "infrastructure/system/stick_hardware_info.hpp"
#include "gui/qt_path.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;
using application::BackupOutcomeStatus;
using application::BackupPreview;
using application::BackupProgress;
using application::BackupStick;
using application::BackupStickOptions;
using application::BackupStickOutcome;
using application::CompactionOutcome;
using application::CompactStickBackup;
using application::CompactStickBackupOptions;
using application::VerifyOutcome;
using infrastructure::stick_backup::BackupStatus;

namespace
{

constexpr char UnderAnotherName[] = " Back this stick up under another name.";

StickBackupController::StickReader &stickReaderForTesting()
{
    static StickBackupController::StickReader reader;
    return reader;
}

StickBackupController::BackupProgressHook &backupProgressHookForTesting()
{
    static StickBackupController::BackupProgressHook hook;
    return hook;
}

StickBackupController::VerifyHook &verifyHookForTesting()
{
    static StickBackupController::VerifyHook hook;
    return hook;
}

infrastructure::system::StickHardwareInfo readStick(const QString &root, const std::string &label)
{
    if (const auto &reader = stickReaderForTesting()) {
        return reader(root);
    }
    return infrastructure::system::readStickHardwareInfo(root.toStdString(), label);
}

QString statusToString(BackupStatus status)
{
    return QString::fromUtf8(std::string(infrastructure::stick_backup::toString(status)).c_str());
}

QString phaseName(BackupProgress::Phase phase)
{
    switch (phase) {
    case BackupProgress::Phase::Scanning: return QStringLiteral("scanning");
    case BackupProgress::Phase::Reading: return QStringLiteral("reading");
    case BackupProgress::Phase::Database: return QStringLiteral("database");
    case BackupProgress::Phase::Writing: return QStringLiteral("writing");
    case BackupProgress::Phase::Verifying: return QStringLiteral("verifying");
    }
    return {};
}

// "1 warning" / "N warnings". The singular is a string of its own so the
// untranslated app says "1 warning" and not "1 warnings"; the plural
// carries %n, so a translation can give both forms (as
// track_import_controller does for "Import %n more tracks").
QString warningCountText(int count)
{
    return count == 1 ? StickBackupController::tr("1 warning") : StickBackupController::tr("%n warnings", "", count);
}

// The same backup file, also when spelled another way.
bool sameArchiveFile(const QString &a, const QString &b)
{
    if (a.isEmpty() || b.isEmpty()) {
        return false;
    }
    const QFileInfo left(a);
    const QFileInfo right(b);
    return left.absoluteFilePath() == right.absoluteFilePath()
        || (left.exists() && right.exists() && left.canonicalFilePath() == right.canonicalFilePath());
}

}  // namespace


void StickBackupController::setStickReaderForTesting(StickReader reader)
{
    stickReaderForTesting() = std::move(reader);
}

void StickBackupController::setBackupProgressHookForTesting(BackupProgressHook hook)
{
    backupProgressHookForTesting() = std::move(hook);
}

void StickBackupController::setVerifyHookForTesting(VerifyHook hook)
{
    verifyHookForTesting() = std::move(hook);
}

struct StickBackupController::PreviewResult
{
    BackupPreview preview;
    QString stickIdentifier;
    QString legacyStickIdentifier;
    // Set when this stick's backup was found in the folder under a name
    // other than the one the page assumed. See findStickArchive().
    QString adoptedArchivePath;
    QString compactRefusal;
    QString deleteRefusal;
    // The backup that stays as it is, for the page to name: this stick's
    // under another name when a typed name points at no archive yet (see
    // m_archiveChosenByName), or one that may be another stick's (#243).
    QString keptArchivePath;
    bool keptMayBeAnotherSticks = false;
    double readMbps = 0.0;  // last measured audio read speed for this stick, 0 = unknown
    QString blockedBy;
    bool stickReadOnly = false;
};

struct StickBackupController::RunResult
{
    QString activity;
    std::shared_ptr<BackupStickOutcome> backup;
    VerifyOutcome verify;
    // What Verify read, as verifyFailed() hands it on.
    QVariantMap verified;
    CompactionOutcome compaction;
    // The backup Compact rewrote, as the run began: the page may point at
    // another one by the time it ends.
    QString compactedArchive;
    QString refusal;
    // Refused because the backup the run would update is not the one the
    // user agreed to: the page points at it, and asks for it (#232).
    QString otherArchive;
};

StickBackupController::StickBackupController(QObject *parent) : QObject(parent)
{
    connect(&m_runWatcher, &QFutureWatcher<std::shared_ptr<RunResult>>::finished, this,
            &StickBackupController::onRunFinished);
    connect(this, &StickBackupController::actionFeedback, this,
            [this](const QString &message, bool) { m_lastFeedback = message; });
    connect(&StickEvents::instance(), &StickEvents::stickBack, this, [this](const QString &mountPoint) {
        if (mountPoint == m_stickRoot && m_notRead) {
            refreshPreview(true);
        }
    });
    // A backup cut off by a pull runs again once the very stick is back,
    // or offers Carry On when it had written its archive onto a stick
    // (#232). backUp() reads the stick and takes its hold again, so a stick
    // swapped meanwhile is still refused there.
    // A page that runs something else then starts nothing by itself
    // later: it offers Carry On once idle.
    connect(&m_rerun, &PulledTaskRerun::rerunNow, this, [this] {
        if (busy() || m_pending) {
            m_rerun.offerCarryOnInstead();
            return;
        }
        backUp();
    });
    connect(&m_rerun, &PulledTaskRerun::carryOnChanged, this, [this] {
        // What the archive was when Carry On was offered: changed by the
        // time it is pressed, the offer goes.
        m_archiveAtOffer = m_rerun.carryOnOffered() ? archiveStamp() : QString();
        emit carryOnChanged();
    });
    connect(this, &StickBackupController::busyChanged, this, &StickBackupController::carryOnChanged);
    connect(&m_rerun, &PulledTaskRerun::backWithProblems, this, [this](const QString &message) {
        setErrorMessage(message);
        emit actionFeedback(message, true);
    });
}

StickBackupController::~StickBackupController()
{
    // A pending decision that never got made is left to journal recovery
    // (= discard) on the next open; nothing to do here but let it go.
    //
    // The window's controllers are StickJobs', which lets go of one only
    // once it runs nothing (#342): leaving the page no longer comes here
    // with a run going. One made elsewhere (a test) still may:
    // a run still going is asked to stop and waited for, even if that
    // freezes the window on a stick that hangs: a keep or a discard runs
    // through m_pending, which goes with this object, and handing either
    // on would leave it writing the archive through a freed pointer (see
    // docs/async-requests.md, "Writes are different").
    m_cancel.cancel();
    awaitQuietly(m_runWatcher);
}

void StickBackupController::configure(const QString &stickLabel, const QString &rekordboxPath, const QString &enginePath,
                                      const QString &backupDirectory)
{
    QString anyPath = enginePath.isEmpty() ? rekordboxPath : enginePath;
    // Another stick on the page: nothing of the last one runs again.
    const bool anotherStick = pathToQString(pathFromQString(anyPath).parent_path()) != m_stickRoot;
    if (anotherStick) {
        m_rerun.cancel();
    }
    // Nor does what was said about its backup stay.
    if (anotherStick || stickLabel != m_stickLabel || backupDirectory != m_backupDirectory) {
        setErrorMessage({});
    }
    m_stickLabel = stickLabel;
    m_rekordboxPath = rekordboxPath;
    m_enginePath = enginePath;
    m_stickRoot = pathToQString(pathFromQString(anyPath).parent_path());
    m_stickIdAtRead = EditSessionRegistry::instance()->strongStickIdentityAt(m_stickRoot);
    m_halfRestoredConfirmedArchive.clear();
    m_newArchiveOnly.clear();
    m_backupDirectory = backupDirectory;
    m_archiveAttempt = 1;
    m_nameCollidedWith.clear();
    m_archiveChosenByName = false;
    m_adoptedArchivePath.clear();
    m_retargetAfterRun = false;
    m_archivePath = archivePathForLabel(backupDirectory, stickLabel, m_archiveAttempt);
    // Another stick, another folder: what the page knew was the last
    // archive's, and Compact or Verify would be offered for this one on
    // the strength of it until the preview below comes back.
    forgetArchiveState();
    // The field starts out holding the stick's name rather than empty: it
    // is what the backup would be called anyway, and a filled field says
    // so where a placeholder only hinted at it. refresh() replaces it with
    // the stored name if this stick's backup already has one.
    m_backupName = backupNameFor(QString(), stickLabel);
    m_savedBackupName.clear();
    m_backupNameIsDefault = true;
    m_previewSettled = false;
    emit backupNameChanged();
    emit configuredChanged();
    refresh();
}

BackupStickOptions StickBackupController::baseOptions() const
{
    BackupStickOptions options;
    options.stickRoot = pathFromQString(m_stickRoot);
    options.archivePath = pathFromQString(m_archivePath);
    options.stickIdentifier = m_stickIdentifier.toStdString();
    options.legacyStickIdentifier = m_legacyStickIdentifier.toStdString();
    options.laterName =
        m_archiveAttempt > 1 || (!m_adoptedArchivePath.isEmpty() && m_archivePath == m_adoptedArchivePath);
    options.stickLabel = m_stickLabel.toStdString();
    options.archiveHeldByCaller = m_pending != nullptr;
    options.sourceReadOnly = m_stickReadOnly;
    // Only when it actually changed. Leaving it unset is what tells
    // BackupStick to keep the name the previous generation had, and an
    // update that merely ran without anyone touching the field must not
    // count as "the user cleared the name".
    //
    // The default the field starts out holding is not a change until a
    // preview has come back and said this stick's backup has no name of
    // its own. The page offers Back Up Now only once a preview has ended,
    // but that one may have failed, and backUp() itself does not wait for
    // one; without this the stick's label would be stamped
    // over a name its owner chose, or over every name at all if the
    // preview failed and the stored one was never read.
    if (shouldRecordBackupName(m_backupNameIsDefault, m_previewSettled, m_backupName, m_savedBackupName)) {
        options.userName = m_backupName.toStdString();
    }
    return options;
}

void StickBackupController::refresh()
{
    refreshPreview(false);
}

void StickBackupController::refreshPreview(bool restart)
{
    // busy() also covers backup/verify/compact -- refresh() used to guard
    // only against a second preview racing its own watcher, so a preview
    // during an actual run was reachable straight from the UI. Harmless
    // now that BackupStick/CompactStickBackup take an archive-level write
    // lock, but still wasted work and a stale-looking read while the
    // write it's about to report on is still in flight.
    //
    // A preview still running for another configuration is superseded,
    // never waited on; one for this configuration answers this request,
    // unless something just changed the backup (restart: a run, a delete,
    // a rename), when what it read is out of date. A preview takes no
    // token, so each one superseded runs out on its own: asking again for
    // the same thing must not start another.
    if (m_stickRoot.isEmpty() || busy()) {
        return;
    }
    BackupStickOptions options = baseOptions();
    QString label = m_stickLabel;
    QString root = m_stickRoot;
    const QString key = m_archivePath + QLatin1Char('\n') + root + QLatin1Char('\n') + m_backupName;
    const bool chosenByName = m_archiveChosenByName;
    const QString rekordboxPath = m_rekordboxPath;
    const QString enginePath = m_enginePath;
    AsyncRequest<std::shared_ptr<PreviewResult>>::Work work = [options, label, root, chosenByName, rekordboxPath,
                                                               enginePath](application::CancellationToken cancel) mutable {
        // Superseded, cancelled or left before it got going: nothing to
        // read. And the walk inside the preview stops on the same token.
        cancel.throwIfCancelled();
        options.cancel = cancel;
        auto result = std::make_shared<PreviewResult>();
        // Each time: another stick with this name may be there by now.
        const auto info = readStick(root, label.toStdString());
        options.stickIdentifier = info.stickIdentifier;
        options.legacyStickIdentifier = info.legacyStickIdentifier;
        result->stickIdentifier = QString::fromStdString(options.stickIdentifier);
        result->legacyStickIdentifier = QString::fromStdString(options.legacyStickIdentifier);
        // Only asked for a backup the identifiers cannot vouch for.
        options.readLibraryIdentity = libraryIdentityReader(rekordboxPath, enginePath, false, options.cancel);
        // Only when the page's guess is not there, or not certainly this
        // stick's: opening every file in the folder costs a read of each.
        //
        // After a typed name the path is not a guess but the choice, so
        // the backup found elsewhere is only named, never taken: the
        // next run is a new backup, and that one stays.
        //
        // Nor is one that may be another stick's: that is named as well.
        //
        // And never instead of one that is there but refused, such as a
        // dead link, which exists() calls missing: the other may be kept as
        // it is on purpose, or be another stick's under the same label.
        // One there that only may be this stick's, by its label or size,
        // gives way to one that certainly is, or, when it holds another
        // library, to one that holds this stick's.
        std::error_code archiveEc;
        const bool refused = !application::refusalFor(options.archivePath, application::ArchiveAction::Update).empty();
        const bool exists = fs::exists(options.archivePath, archiveEc);
        bool weak = false;
        if (!refused && exists && !chosenByName) {
            const application::StickBackupDescription there = application::RestoreStickBackup::describe(options.archivePath);
            weak = there.error.empty()
                && !application::identifiersDecide(options, there.stickIdentifier, there.stickLabel).has_value();
        }
        if (!refused && (!exists || weak)) {
            fs::path possible;
            std::vector<fs::path> undecided;
            fs::path found = application::findStickArchive(
                options.archivePath.parent_path(), options.stickIdentifier, label.toStdString(),
                options.legacyStickIdentifier, &possible, &undecided);
            if (found.empty()) {
                found = application::findByLibrary(options, undecided);
            }
            if (found.empty() || chosenByName) {
                result->keptArchivePath = pathToQString(found.empty() ? possible : found);
                result->keptMayBeAnotherSticks = found.empty();
            } else {
                options.archivePath = found;
                options.laterName = true;
                result->adoptedArchivePath = pathToQString(found);
            }
        }
        cancel.throwIfCancelled();
        result->preview = BackupStick::preview(options);
        result->compactRefusal =
            QString::fromStdString(application::refusalFor(options.archivePath, application::ArchiveAction::Compact));
        result->deleteRefusal =
            QString::fromStdString(application::refusalFor(options.archivePath, application::ArchiveAction::Delete));
        cancel.throwIfCancelled();
        // The newest streaming rate USB Stick Performance recorded for
        // this stick on this computer, if it ever measured it; otherwise
        // the ETA stays unknown.
        try {
            infrastructure::local::StickPerformanceHistory history;
            history.adoptLegacyRecords(options.legacyStickIdentifier, options.stickIdentifier);
            auto records = history.forStick(options.stickIdentifier);
            for (auto it = records.rbegin(); it != records.rend(); ++it) {
                if (it->streamingBytesPerSecond > 0.0) {
                    result->readMbps = it->streamingBytesPerSecond / (1024.0 * 1024.0);
                    break;
                }
            }
        } catch (const std::exception &) {
            // No history is not an error; the ETA just stays unknown.
        }
        result->blockedBy = QString::fromStdString(infrastructure::system::conflictingDjSoftwareName());
        result->stickReadOnly = infrastructure::media::isMountedReadOnly(root.toStdString());
        return result;
    };
    AsyncRequest<std::shared_ptr<PreviewResult>>::Ending ending{
        [this](std::shared_ptr<PreviewResult> &&result) { onPreviewFinished(result, {}); },
        [this](const QString &message) { onPreviewFinished(nullptr, message); },
        nullptr,
    };
    if (restart) {
        m_preview.restart(key, root, std::move(work), std::move(ending));
    } else {
        m_preview.start(key, root, std::move(work), std::move(ending));
    }
}

void StickBackupController::onPreviewFinished(const std::shared_ptr<PreviewResult> &result, const QString &thrown)
{
    // What a run, Verify Backup or a refusal said stays until the next
    // action or another name: it says more than this look, which often fails
    // for the same reason (#654). Only this look's own message is replaced.
    const auto show = [this](const QString &message) {
        // A run or "Replace it" that met the same has also said what became
        // of the backup: that goes once the stick is read again.
        if (m_errorMessage.startsWith(QStringLiteral("The stick could not be read"))) {
            m_errorIsPreviews = true;
        } else if (m_errorMessage.isEmpty() || m_errorIsPreviews) {
            setErrorMessage(message);
            m_errorIsPreviews = true;
        }
    };
    m_notRead = !thrown.isEmpty() || (result && result->preview.stickNotRead);
    if (!thrown.isEmpty()) {
        show(QStringLiteral("Could not read the stick or its backup: ") + thrown);
    }
    if (result) {
        if (!result->preview.stickNotRead && m_errorIsPreviews
            && m_errorMessage != QString::fromStdString(result->preview.error)) {
            setErrorMessage({});
        }
        m_stickIdentifier = result->stickIdentifier;
        m_legacyStickIdentifier = result->legacyStickIdentifier;
        // The preview found this stick's backup under a name the page did
        // not guess. Take it, or every later action -- update, changelog,
        // rename, replace -- keeps addressing the file that is not there.
        if (!result->adoptedArchivePath.isEmpty() && result->adoptedArchivePath != m_archivePath) {
            m_archivePath = result->adoptedArchivePath;
            m_adoptedArchivePath = m_archivePath;
            emit configuredChanged();
        }
        const BackupPreview &p = result->preview;
        QVariantMap last;
        last["exists"] = p.archiveExists;
        last["error"] = QString::fromStdString(p.error);
        last["updateRefusal"] = QString::fromStdString(p.updateRefused);
        last["compactRefusal"] = result->compactRefusal;
        last["deleteRefusal"] = result->deleteRefusal;
        last["keptArchiveName"] = p.archiveExists || result->keptArchivePath.isEmpty()
                                      ? QString()
                                      : QFileInfo(result->keptArchivePath).fileName();
        last["keptMayBeAnotherSticks"] = result->keptMayBeAnotherSticks;
        if (p.previousStatus) {
            setBackupStatus(last, *p.previousStatus, p.previousWholeLibraryFrom, p.previousLibrariesHeld);
            last["createdAt"] = QDateTime::fromSecsSinceEpoch(p.previousCreatedAtUnix).toString(Qt::ISODate);
            last["label"] = QString::fromStdString(p.previousLabel);
            last["identifierMismatch"] = p.identifierMismatch;
        }

        // "<name>.zip" is already a different stick's backup. Updating it
        // with this stick would diff the newcomer against it and record
        // every file of the other stick as removed, so the default is to
        // step to the next free name rather than to refuse and stop. The
        // colliding archive is left exactly as it is.
        //
        // The cap is not defensive decoration: each step re-previews, and
        // a directory of same-named archives would otherwise walk forever
        // on a page that looks merely slow.
        static constexpr int MaxNameAttempts = 20;
        if (p.identifierMismatch && !m_adoptedArchivePath.isEmpty() && m_archivePath == m_adoptedArchivePath) {
            // Taken for its identifier, which it no longer has: no name
            // collided, so look again from the first one.
            m_adoptedArchivePath.clear();
            m_archiveAttempt = 1;
            m_nameCollidedWith.clear();
            m_archivePath = namedArchivePath(m_archiveAttempt);
            forgetArchiveState();
            emit configuredChanged();
            refresh();
            return;
        }
        if (p.identifierMismatch && m_archiveAttempt < MaxNameAttempts) {
            // The first one only: further on are other sticks' backups.
            if (m_archiveAttempt == 1) {
                m_nameCollidedWith = QString::fromStdString(p.previousLabel);
                m_collidedArchivePath = m_archivePath;
                m_collidedStickIdentifier = p.previousIdentifier;
            }
            ++m_archiveAttempt;
            m_archivePath = namedArchivePath(m_archiveAttempt);
            forgetArchiveState();
            emit configuredChanged();
            refresh();
            return;
        }
        last["name"] = QString::fromStdString(p.previousUserName);
        // Adopt the stored name, unless the field is being edited right
        // now: a preview finishing mid-typing must not overwrite what is
        // in the box. An edit is only in flight when the two differ --
        // except straight after configure(), where they differ because the
        // field holds the default name and nobody has typed anything.
        const QString stored = QString::fromStdString(p.previousUserName);
        if (m_backupNameIsDefault || m_backupName == m_savedBackupName) {
            const QString shown = backupNameFor(stored, m_stickLabel);
            if (m_backupName != shown) {
                m_backupName = shown;
                emit backupNameChanged();
            }
            // Still only a default while this backup has no name of its own.
            m_backupNameIsDefault = stored.trimmed().isEmpty();
        }
        m_savedBackupName = stored;
        // The stored name is known now, so the default may be written.
        m_previewSettled = true;

        // An archive written before the file was named after the backup
        // still sits under the stick's label. Move it once, so the file a
        // person finds in the folder is the one they named -- and only
        // when the destination is free, since renaming over another
        // backup would destroy it. Never after a typed name: that name
        // chose this file, and a move would point it at another. And only
        // one with this stick's identifier: without it the file may be
        // another stick's (#243). The next update that has something to
        // copy records it. A stick that has only its label and size never
        // gets that far: there the library decided, as it will next time.
        const bool hasOwnIdentifier = !m_stickIdentifier.isEmpty()
            && !infrastructure::system::isFallbackStickIdentifier(m_stickIdentifier.toStdString(),
                                                                  m_stickLabel.toStdString());
        const bool certainlyThisSticks = !p.stickNotRead && !p.identifierMismatch && p.archiveExists
            && (!hasOwnIdentifier || p.previousIdentifier == m_stickIdentifier.toStdString());
        if (certainlyThisSticks && !m_archiveChosenByName && !stored.isEmpty() && !busy() && !m_backupDirectory.isEmpty()) {
            const QString target = archivePathFor(m_backupDirectory, stored, m_stickLabel, 1);
            // Never back onto the plain label when this page stepped off
            // it on purpose: that file is the other stick's backup, and
            // the step is the only thing keeping the two apart. Reachable
            // since the name defaults to the label, which makes the
            // target and the collided name the same file.
            const bool wouldWalkBackIntoTheCollision =
                m_archiveAttempt > 1 && target == archivePathForLabel(m_backupDirectory, m_stickLabel, 1);
            // Nor a write-protected one (the release rig's references) or a
            // link: those keep the name they were given.
            if (!wouldWalkBackIntoTheCollision && target != m_archivePath
                && application::refusalFor(pathFromQString(m_archivePath), application::ArchiveAction::Rename).empty()
                && renameArchiveTo(target)) {
                // The archive is called after its name now, so the label
                // collision this page stepped around is no longer the one
                // it is in. Left standing, the page kept offering to
                // replace "the other stick's backup" at a path that had
                // become this stick's own.
                m_archiveAttempt = 1;
                m_nameCollidedWith.clear();
                m_adoptedArchivePath = m_archivePath;
                refresh();
                return;
            }
        }
        last["archiveBytes"] = static_cast<qlonglong>(p.archiveBytes);
        last["entries"] = static_cast<qlonglong>(p.unchanged + p.changed);
        m_lastBackup = last;

        QVariantMap since;
        since["added"] = static_cast<qlonglong>(p.added);
        since["changed"] = static_cast<qlonglong>(p.changed);
        since["removed"] = static_cast<qlonglong>(p.removed);
        since["unchanged"] = static_cast<qlonglong>(p.unchanged);
        since["databaseChanged"] = p.databaseChanged;
        since["bytesToRead"] = static_cast<qlonglong>(p.bytesToRead);
        since["stickBytes"] = static_cast<qlonglong>(p.stickBytes);
        since["entriesOnStick"] = static_cast<qlonglong>(p.entriesOnStick);
        since["freeBytes"] = static_cast<qlonglong>(p.freeBytesAtDestination);
        since["enoughFreeSpace"] = p.enoughFreeSpace;
        since["uniformShiftSeconds"] = static_cast<qlonglong>(p.uniformShiftSeconds);
        since["readMbps"] = result->readMbps;
        since["estimatedSeconds"] =
            result->readMbps > 0 ? static_cast<int>(static_cast<double>(p.bytesToRead) / (result->readMbps * 1024.0 * 1024.0)) : -1;
        since["skippedCount"] = static_cast<qlonglong>(p.skipped.size());
        m_sinceLastBackup = since;

        QVariantMap dead;
        dead["deadBytes"] = static_cast<qlonglong>(p.deadBytes);
        dead["archiveBytes"] = static_cast<qlonglong>(p.archiveBytes);
        dead["ratio"] = p.archiveBytes > 0 ? static_cast<double>(p.deadBytes) / static_cast<double>(p.archiveBytes) : 0.0;
        dead["suggested"] = p.deadBytes > 0
                            && (dead["ratio"].toDouble() >= infrastructure::stick_backup::SuggestCompactionRatio
                                || p.deadBytes >= infrastructure::stick_backup::SuggestCompactionBytes);
        m_deadSpace = dead;
        m_blockedBy = result->blockedBy;
        m_stickReadOnly = result->stickReadOnly;
        // The page has moved on to a name that is still free.
        if (!m_anotherSticksMessage.isEmpty() && !p.archiveExists && p.error.empty() && p.updateRefused.empty()
            && m_errorMessage == m_anotherSticksMessage + QLatin1String(UnderAnotherName)) {
            setErrorMessage(m_anotherSticksMessage + QStringLiteral(" Press Back Up Now again to make a new one."));
        }
        if (!p.error.empty()) {
            show(QString::fromStdString(p.error));
        }
    }
    emit previewChanged();
    emit busyChanged();
}

void StickBackupController::setActivity(const QString &activity)
{
    if (m_activity == activity) {
        return;
    }
    m_activity = activity;
    emit busyChanged();
}

void StickBackupController::resetProgress()
{
    m_phase.clear();
    m_filesDone = m_filesTotal = m_bytesDone = m_bytesTotal = 0;
    m_bytesPerSecond = 0.0;
    m_etaSeconds = -1;
    m_currentFile.clear();
    m_waiting = false;
    m_progressFraction = -1.0;
    m_keepAlive.stop();
    m_progressClock.start();
    m_estimate.restart(0, 0);
    emit progressChanged();
}

void StickBackupController::applySimpleProgress(const QString &phase, qlonglong bytesDone, qlonglong bytesTotal,
                                               qlonglong filesDone, qlonglong filesLeft)
{
    m_phase = phase;
    m_bytesDone = bytesDone;
    m_bytesTotal = bytesTotal;
    // Speed and time left come from one TransferEstimate. A backup reads,
    // so a small file costs little: the estimate starts at the read cost.
    const qlonglong bytesLeft = std::max<qlonglong>(0, bytesTotal - bytesDone);
    m_estimate.update(m_progressClock.elapsed(), bytesDone, bytesLeft, filesDone, filesLeft);
    m_bytesPerSecond = m_estimate.bytesPerSecond();
    m_etaSeconds = m_estimate.etaSeconds();
    m_waiting = m_estimate.waiting();
    m_progressFraction = bytesTotal > 0 ? m_estimate.fraction() : -1.0;
    if (bytesTotal > 0) {
        m_keepAlive.feed({bytesDone, bytesLeft, filesDone, filesLeft});
    } else {
        m_keepAlive.stop();
    }
    emit progressChanged();
}

void StickBackupController::keepEstimateAlive()
{
    if (!(busy())) {
        m_keepAlive.stop();
        return;
    }
    // Nothing came from the use case since the last look (a stick that
    // stands still sends nothing): ask the estimate again with the same
    // numbers, the clock has moved on. Say so only when what is shown
    // changed.
    const auto &last = m_keepAlive.last();
    m_estimate.update(m_progressClock.elapsed(), last.bytesMoved, last.bytesLeft, last.filesDone, last.filesLeft);
    const double bytesPerSecond = m_estimate.bytesPerSecond();
    const int etaSeconds = static_cast<int>(m_estimate.etaSeconds());
    const bool waiting = m_estimate.waiting();
    const double fraction = m_progressFraction < 0.0 ? -1.0 : m_estimate.fraction();
    if (bytesPerSecond == m_bytesPerSecond && etaSeconds == m_etaSeconds && waiting == m_waiting && fraction == m_progressFraction) {
        return;
    }
    m_progressFraction = fraction;
    m_bytesPerSecond = bytesPerSecond;
    m_etaSeconds = etaSeconds;
    m_waiting = waiting;
    emit progressChanged();
}

void StickBackupController::applyProgress(const BackupProgress &progress)
{
    m_filesDone = static_cast<qlonglong>(progress.filesDone);
    m_filesTotal = static_cast<qlonglong>(progress.filesTotal);
    m_currentFile = QString::fromStdString(progress.currentFile);
    // filesDone and filesTotal count the files that bytesTotal counts
    // (the planned reads and the database sets), so they can say how many
    // are still to come. Only the reading phases know that.
    const bool reading = progress.phase == BackupProgress::Phase::Reading || progress.phase == BackupProgress::Phase::Database;
    applySimpleProgress(phaseName(progress.phase), static_cast<qlonglong>(progress.bytesDone),
                        static_cast<qlonglong>(progress.bytesTotal), static_cast<qlonglong>(progress.filesDone),
                        reading ? static_cast<qlonglong>(progress.filesTotal) - static_cast<qlonglong>(progress.filesDone) : 0);
}

QString StickBackupController::archiveFolder(const QString &archive) const
{
    return QFileInfo(archive.isEmpty() ? m_archivePath : archive).absolutePath();
}

bool StickBackupController::archiveOnStick(const QString &archive) const
{
    return archiveDirIsOnStick(archiveFolder(archive), m_stickRoot);
}

std::pair<QString, QString> StickBackupController::archiveStick(const QString &archive) const
{
    if (archiveOnStick(archive)) {
        return {};
    }
    auto *registry = EditSessionRegistry::instance();
    const QString root = registry->listedStickRootHolding(archiveFolder(archive));
    if (root.isEmpty() || application::samePath(root.toStdString(), m_stickRoot.toStdString())) {
        return {};
    }
    const QString id = registry->libraryIdForPath(root);
    return id.isEmpty() ? std::pair<QString, QString>{} : std::pair<QString, QString>{root, id};
}

void StickBackupController::holdArchiveDrive(const QString &purpose, const QString &archive)
{
    QString root;
    if (!archiveOnStick(archive)) {
        root = EditSessionRegistry::instance()->listedDriveRootHolding(archiveFolder(archive));
        if (!root.isEmpty() && application::samePath(root.toStdString(), m_stickRoot.toStdString())) {
            root.clear();
        }
    }
    if (root.isEmpty()) {
        m_writeHold.setJobPlaces({}, {}, {});
        return;
    }
    m_writeHold.setJobPlaces(purpose, EditSessionRegistry::instance()->drivePlaces(root),
                             pathToQString(pathFromQString(root).filename()));
}

bool StickBackupController::enterDirectWrite(std::function<void()> retry, DirectWriteHold::Kind kind,
                                             const QString &drivePurpose, const QString &archive)
{
    const QString libraryId = EditSessionRegistry::instance()->libraryIdForPath(m_stickRoot);
    // The stick the archive goes to, if another one (#371): verify,
    // compact, keep and discard work on the archive there.
    const auto [archiveRoot, archiveId] = archiveStick(archive);
    QStringList ids{libraryId};
    QStringList places;
    if (!archiveId.isEmpty() && archiveId != libraryId) {
        ids << archiveId;
        places = QStringList{QString(), archiveRoot};
    }
    // The drive itself, by its places: it may have no library, or share
    // this one's id (#371).
    holdArchiveDrive(drivePurpose, archive);
    // Latches a pulled write only when the archive is on this stick.
    if (auto refusal = m_writeHold.acquire(ids, m_stickLabel, std::move(retry), places, {}, kind,
                                          archiveOnStick(archive) ? QStringList() : QStringList{libraryId})) {
        if (refusal->showsLockedDialog()) {
            emit lockRefused(refusal->holder, m_writeHold.refusedLibraryId());

        }
        return false;
    }
    return true;
}

void StickBackupController::backUp()
{
    if (busy() || m_pending || m_stickRoot.isEmpty()) {
        emit actionFeedback(QStringLiteral("Still busy. Try again once the current operation finishes."), true);
        return;
    }
    if (askIfHalfRestored()) {
        return;
    }
    // Only the stick the page looked at: its name, its backup and what has
    // changed since are all on the page.
    const QString libraryId = EditSessionRegistry::instance()->libraryIdForPath(m_stickRoot);
    // The stick is the backup's until the run ends (#402): no cache or
    // journal rollback of this process writes to it, and it is not ejected.
    // The stick the archive is written to, if another one (#371): held
    // with this one, as "backup-archive", so it neither saves nor ejects
    // meanwhile.
    const auto [archiveRoot, archiveId] = archiveStick();
    QStringList ids{libraryId};
    QStringList places{m_stickRoot};
    QStringList strongIds{m_stickIdAtRead};
    if (!archiveId.isEmpty() && archiveId != libraryId) {
        ids << archiveId;
        places << archiveRoot;
        strongIds << QString();
    }
    // The drive itself, by its places, so it is not ejected or formatted
    // meanwhile also when it has no library (a blank stick, a plain USB
    // disk) or shares this stick's id (a twin after an exact clone).
    holdArchiveDrive(QStringLiteral("backup-archive"));
    if (auto refusal = m_writeHold.acquire(ids, m_stickLabel, [this] { backUp(); }, places,
                                          strongIds, DirectWriteHold::Kind::ExclusiveOfWrites,
                                          archiveOnStick() ? QStringList() : QStringList{libraryId},
                                          QStringLiteral("backup"), m_stickRoot)) {
        if (refusal->kind == DirectWriteHold::Refusal::Kind::NotTheStick) {
            configure(m_stickLabel, m_rekordboxPath, m_enginePath, m_backupDirectory);
            setStatusMessage({});
            setErrorMessage(refusal->message);
            emit actionFeedback(refusal->message, true);
        } else if (refusal->showsLockedDialog()) {
            emit lockRefused(refusal->holder, m_writeHold.refusedLibraryId());
        }
        return;
    }
    {
        // The sticks it works on: this one, and the drive the archive is
        // written to when that is another (#232). A drive with no library
        // id is listed too: it cannot be told again when it comes back, so
        // nothing runs by itself and the user starts it.
        std::vector<PulledTaskRerun::Stick> sticks{{m_stickRoot, m_rekordboxPath, m_enginePath}};
        const QString archiveDrive = archiveDriveRoot();
        if (!archiveDrive.isEmpty()) {
            sticks.push_back({archiveDrive, {}, {}});
        }
        m_archiveOnAStick = archiveOnStick() || !archiveDrive.isEmpty();
        m_rerun.begin(tr("The backup of USB Stick %1").arg(m_stickLabel), sticks);
    }
    setErrorMessage({});
    setStatusMessage({});
    setActivity(QStringLiteral("backup"));
    resetProgress();
    m_cancel = application::CancellationToken();
    BackupStickOptions options = baseOptions();
    options.cancel = m_cancel;
    options.conflictingProcessProbe = [] { return infrastructure::system::isConflictingDjSoftwareRunning(); };
    QPointer<StickBackupController> self(this);
    auto lastPost = std::make_shared<std::chrono::steady_clock::time_point>();
    options.onProgress = [self, lastPost, hook = backupProgressHookForTesting(),
                          cancel = m_cancel](const BackupProgress &progress) mutable {
        if (hook) {
            hook(progress, cancel);
        }
        auto now = std::chrono::steady_clock::now();
        bool phaseEdge = progress.bytesDone == 0 || progress.bytesDone == progress.bytesTotal;
        if (!phaseEdge && now - *lastPost < std::chrono::milliseconds(100)) {
            return;
        }
        *lastPost = now;
        BackupProgress copy = progress;
        QMetaObject::invokeMethod(
            self, [self, copy] {
                if (self) {
                    self->applyProgress(copy);
                }
            },
            Qt::QueuedConnection);
    };
    const QString rekordboxPath = m_rekordboxPath;
    const QString enginePath = m_enginePath;
    const QString stickRoot = m_stickRoot;
    // Awake for the whole backup: see SleepInhibitor.
    auto keepAwake = SleepInhibitor::hold(QStringLiteral("Backing up a USB stick"));
    // The answer to the half-restored question is for this run only (#232).
    const QString confirmedArchive = std::exchange(m_halfRestoredConfirmedArchive, QString());
    const QString newArchiveOnly = std::exchange(m_newArchiveOnly, QString());
    m_runWatcher.setFuture(QtConcurrent::run([keepAwake, options, stickRoot, rekordboxPath, enginePath,
                                               chosenByName = m_archiveChosenByName, confirmedArchive, newArchiveOnly,
                                               strongId = m_stickIdAtRead]() mutable {
        auto result = std::make_shared<RunResult>();
        result->activity = QStringLiteral("backup");
        result->refusal = refuseIfDjSoftwareRunning();
        if (!result->refusal.isEmpty()) {
            return result;
        }
        // Read here, not taken from the preview, which may not have come
        // back yet, may have failed, or may have looked at another stick
        // with this name: that one's backup would be updated with this
        // one's files, and without an identifier any stick's would.
        const auto info = readStick(stickRoot, options.stickLabel);
        options.stickIdentifier = info.stickIdentifier;
        options.legacyStickIdentifier = info.legacyStickIdentifier;
        options.readLibraryIdentity = libraryIdentityReader(rekordboxPath, enginePath, true, options.cancel);
        if (!newArchiveOnly.isEmpty()) {
            // New Backup on a half-restored stick: that file, made new, or
            // nothing. Looking for this stick's backup would find the good
            // one the restore came from, and update it (#232).
            options.archivePath = pathFromQString(newArchiveOnly);
            std::error_code ec;
            if (fs::exists(options.archivePath, ec) || ec) {
                result->refusal = StickBackupController::tr(
                                      "%1 appeared in the backup folder before the new backup started, so nothing "
                                      "was written. Press Back Up Now again to choose.")
                                      .arg(QFileInfo(newArchiveOnly).fileName());
                return result;
            }
        } else if (!chosenByName && application::takeCertainArchive(options)) {
            // For the same reasons the backup itself is looked for again. A
            // typed name is a choice, and stays. The page's default name is
            // for a backup without one. The preview after the run brings
            // this backup to the page.
            options.userName.reset();
        }
        // A half-restored stick updates only the backup the user agreed to,
        // checked here on the file the run writes: the search above, or a
        // preview after the question, may have moved to another (#232).
        if (newArchiveOnly.isEmpty() && !strongId.isEmpty()) {
            const QString writing = pathToQString(options.archivePath);
            if (!sameArchiveFile(writing, confirmedArchive)
                && UnfinishedRestoreStore().find(strongId).lookup != UnfinishedRestoreStore::Lookup::None) {
                result->refusal = StickBackupController::tr(
                                      "This USB Stick is only partly restored, and the backup to update is %1. Nothing "
                                      "was written. Press Back Up Now again to decide for that backup.")
                                      .arg(QFileInfo(writing).fileName());
                result->otherArchive = writing;
                return result;
            }
        }
        // Stopped at any point up to here (the DJ software scan, the
        // archive search, its library read) must not go on to execute():
        // that starts a new "<label>.zip" and asks keep or discard. End as
        // a cancel inside the run ends.
        if (options.cancel.cancelled()) {
            auto stopped = std::make_shared<BackupStickOutcome>();
            stopped->status = BackupOutcomeStatus::Cancelled;
            stopped->message = "Cancelled. The backup was not changed.";
            result->backup = stopped;
            return result;
        }
        options.stickStillThere = [stickRoot, label = options.stickLabel, identifier = info.stickIdentifier] {
            return readStick(stickRoot, label).stickIdentifier == identifier;
        };
        options.anotherStickThere = [stickRoot, label = options.stickLabel, identifier = info.stickIdentifier] {
            const auto there = readStick(stickRoot, label);
            return !there.identifierIsFallback && there.stickIdentifier != identifier;
        };
        // The library's content identity goes into the manifest header so
        // the stick list can later tell "this backup is of that library"
        // regardless of which stick (or format) it ends up on. Read-only,
        // and a failure here just leaves the previous fingerprint in place.
        //
        // Handed to the backup to call rather than read here: it takes it
        // once the copy is done, so the header describes what the archive
        // holds. Read FRESH, around the catalog cache, because the cache
        // answers for the catalogs as it last saw them and the archive
        // holds them as they are -- the two disagreeing is what put 143
        // tracks in a header over catalogs holding 156.
        options.readLibraryFingerprint = [rekordboxPath, enginePath, cancel = options.cancel]() -> std::string {
            const auto fingerprint = readLibraryFingerprintUncached(rekordboxPath, enginePath, cancel);
            return fingerprint ? fingerprint->serialize() : std::string();
        };
        result->backup = std::make_shared<BackupStickOutcome>(BackupStick::execute(options));
        // A finished backup that could not list part of the stick, or kept
        // files only in part: the next full restore onto it compares every
        // file that looks unchanged (#407). keptOld stays out: it also
        // counts files that went away between the walk and the read, and
        // a false note would slow every restore for months.
        const BackupStickOutcome &done = *result->backup;
        if (done.status == BackupOutcomeStatus::Complete && (done.keptUnseen > 0 || !done.salvaged.empty())) {
            noteStickTrouble(stickWriteKeyFor(pathToUtf8(pathFromQString(stickRoot)), options.stickLabel),
                             domain::StickTroubleNote::Event::ReadError);
        }
        return result;
    }));
}

bool StickBackupController::askIfHalfRestored()
{
    if (m_stickIdAtRead.isEmpty() || sameArchiveFile(m_halfRestoredConfirmedArchive, m_archivePath)) {
        return false;
    }
    // Asked anew: an answer for another backup does not count.
    m_halfRestoredConfirmedArchive.clear();
    m_newArchiveOnly.clear();
    const auto found = UnfinishedRestoreStore().find(m_stickIdAtRead);
    if (found.lookup == UnfinishedRestoreStore::Lookup::None) {
        return false;
    }
    QVariantMap info;
    if (found.lookup == UnfinishedRestoreStore::Lookup::Unknown) {
        info[QStringLiteral("unknown")] = true;
    } else {
        info[QStringLiteral("backupName")] = found.restore.backupName;
        info[QStringLiteral("sameBackup")] = sameArchiveFile(found.restore.archivePath, m_archivePath);
    }
    info[QStringLiteral("archive")] = m_archivePath;
    emit halfRestoredStick(info);
    return true;
}

void StickBackupController::backUpAnyway(const QString &archive)
{
    if (busy() || m_pending || m_stickIdAtRead.isEmpty()) {
        return;
    }
    m_halfRestoredConfirmedArchive = archive;
    backUp();
}

void StickBackupController::backUpToNewFile()
{
    if (busy() || m_pending || m_stickIdAtRead.isEmpty()) {
        return;
    }
    // The first free numbered name: the backup the restore came from, and
    // every other one in the folder, stays as it is.
    for (int attempt = 2; attempt < 1000; ++attempt) {
        const QString candidate = namedArchivePath(attempt);
        if (!QFileInfo::exists(candidate)) {
            m_archiveAttempt = attempt;
            m_archivePath = candidate;
            forgetArchiveState();
            emit configuredChanged();
            m_newArchiveOnly = candidate;
            m_halfRestoredConfirmedArchive = candidate;
            backUp();
            return;
        }
    }
    setErrorMessage(QStringLiteral("No free name was found for a new backup in %1.").arg(m_backupDirectory));
    emit actionFeedback(m_errorMessage, true);
}

void StickBackupController::cancel()
{
    m_cancel.cancel();
    // Stopped by the user: nothing runs again, and no Carry On.
    m_rerun.cancel();
}

void StickBackupController::keepPartial()
{
    if (!m_pending || busy()) {
        return;
    }
    if (!enterDirectWrite([this] { keepPartial(); }, DirectWriteHold::Kind::ExclusiveOfWrites)) {
        return;
    }
    // Every other action clears the banner on the way in; these two did
    // not, so a red error from before the cancel sat above "Discarded the
    // interrupted backup." and read as though the discard had failed.
    setErrorMessage({});
    setActivity(QStringLiteral("decide"));
    application::PendingBackup *pending = m_pending.get();
    // Awake while the archive is committed or rolled back: see SleepInhibitor.
    auto keepAwake = SleepInhibitor::hold(QStringLiteral("Finishing a stick backup"));
    m_runWatcher.setFuture(QtConcurrent::run([keepAwake, pending]() {
        auto result = std::make_shared<RunResult>();
        result->activity = QStringLiteral("keep");
        result->backup = std::make_shared<BackupStickOutcome>(pending->keep());
        return result;
    }));
}

void StickBackupController::discardPartial()
{
    if (!m_pending || busy()) {
        return;
    }
    if (!enterDirectWrite([this] { discardPartial(); }, DirectWriteHold::Kind::ExclusiveOfWrites)) {
        return;
    }
    // Every other action clears the banner on the way in; these two did
    // not, so a red error from before the cancel sat above "Discarded the
    // interrupted backup." and read as though the discard had failed.
    setErrorMessage({});
    setActivity(QStringLiteral("decide"));
    application::PendingBackup *pending = m_pending.get();
    // Awake while the archive is committed or rolled back: see SleepInhibitor.
    auto keepAwake = SleepInhibitor::hold(QStringLiteral("Discarding a partial stick backup"));
    m_runWatcher.setFuture(QtConcurrent::run([keepAwake, pending]() {
        auto result = std::make_shared<RunResult>();
        result->activity = QStringLiteral("discard");
        result->backup = std::make_shared<BackupStickOutcome>(pending->discard());
        return result;
    }));
}

void StickBackupController::deleteBackup(const QString &path, const QString &stamp)
{
    if (busy() || m_pending || path.isEmpty()) {
        return;
    }
    // The archive is part of this stick's library as far as other
    // instances are concerned; deleting it takes the same lock a backup
    // writing to it does.
    if (!enterDirectWrite([this, path, stamp] { deleteBackup(path, stamp); }, DirectWriteHold::Kind::Exclusive,
                          QStringLiteral("archive-delete"), path)) {
        return;
    }
    const QString name = QFileInfo(path).fileName();
    const bool pagesOwn = sameArchiveFile(path, m_archivePath);
    // As Manage Backups deletes one: the archive's own lock, its journal
    // too, and not a write-protected one or a link. The yes was for the
    // file Verify read. Written since (a new backup, by this page or another
    // program), it is another one, and may be good (#649): asked under that
    // lock, so that no backup can finish in between.
    const application::DeleteStickBackupResult result =
        application::ManageStickBackups::remove(pathFromQString(path), [&] { return stampOf(path) == stamp; });
    if (result.status == application::DeleteStickBackupResult::Status::Changed) {
        m_writeHold.release(true);
        setErrorMessage(QStringLiteral("\"%1\" was not deleted: it changed after Verify Backup read it, so it may be a "
                                       "newer, good backup. To check it again, choose \"%2\" again under Name, then press "
                                       "Verify Backup.")
                            .arg(name, QFileInfo(path).completeBaseName()));
        emit actionFeedback(m_errorMessage, true);
        refreshPreview(true);
        return;
    }
    // The archive a Carry On would go on with is gone, or could not go.
    if (pagesOwn) {
        m_rerun.cancel();
    }
    const bool gone = result.status == application::DeleteStickBackupResult::Status::Gone;
    // A clean delete lets the mark go at once; a failed one leaves it to the settle timer.
    m_writeHold.release(gone || result.status == application::DeleteStickBackupResult::Status::Deleted);
    if (result.status != application::DeleteStickBackupResult::Status::Deleted && !gone) {
        setErrorMessage(QString::fromStdString(result.message));
        emit actionFeedback(m_errorMessage, true);
    } else {
        setErrorMessage({});
        // Another one than the page's: the next backup updates the page's.
        setStatusMessage(!pagesOwn ? (gone ? QStringLiteral("The backup \"%1\" was already gone.")
                                           : QStringLiteral("Deleted the damaged backup \"%1\"."))
                                         .arg(name)
                         : gone ? QStringLiteral("The backup was already gone. The next backup copies the whole stick again.")
                                : QStringLiteral("Deleted the damaged backup. The next backup copies the whole stick again."));
        emit actionFeedback(m_statusMessage, false);
    }
    refreshPreview(true);
}

QString StickBackupController::damagedBackupMessage(const QString &path, const std::vector<std::string> &damaged)
{
    constexpr qsizetype Named = 3;
    QStringList names;
    bool ownList = false;
    bool files = false;
    bool folders = false;
    for (const std::string &entry : damaged) {
        if (infrastructure::stick_backup::isArchiveMetadataEntry(entry)) {
            ownList = true;
            continue;
        }
        // A folder's entry ends in "/".
        QString name = QString::fromStdString(entry);
        const bool folder = name.endsWith(QLatin1Char('/'));
        if (folder) {
            name.chop(1);
        }
        (folder ? folders : files) = true;
        names << name.section(QLatin1Char('/'), -1);
    }
    QString what = QStringLiteral("the backup's own list is not as it was written");
    if (!names.isEmpty()) {
        const qsizetype count = names.size();
        QString which = names.mid(0, Named).join(QStringLiteral(", "));
        if (count > Named) {
            which += QStringLiteral(" and ") + QString::number(count - Named) + QStringLiteral(" more");
        }
        const QString kind = files && folders ? QStringLiteral("files and folders")
            : folders ? (count == 1 ? QStringLiteral("folder") : QStringLiteral("folders"))
                      : (count == 1 ? QStringLiteral("file") : QStringLiteral("files"));
        what = QString::number(count) + QLatin1Char(' ') + kind
            + (count == 1 ? QStringLiteral(" in it is not as it was written (")
                          : QStringLiteral(" in it are not as they were written ("))
            + which + QLatin1Char(')') + (ownList ? QStringLiteral(", nor is the backup's own list") : QString());
    }
    // All at once: a name may hold a "%1" of its own.
    return QStringLiteral("The backup \"%1\" is damaged: %2. Run Verify Backup again, in case the drive only had a "
                          "hiccup. If it says the same, make a new backup under another name, then delete this one in "
                          "Manage Backups.")
        .arg(QFileInfo(path).fileName(), what);
}

void StickBackupController::verify()
{
    if (busy() || m_pending) {
        return;
    }
    setErrorMessage({});
    setStatusMessage({});
    setActivity(QStringLiteral("verify"));
    resetProgress();
    m_cancel = application::CancellationToken();
    fs::path archive = pathFromQString(m_archivePath);
    // Which file this is about, and for which stick, goes with the result:
    // the page may point elsewhere, and be another stick's, by the time the
    // question is answered (#649).
    const QVariantMap verified{{QStringLiteral("path"), m_archivePath}, {QStringLiteral("stickId"), m_stickIdAtRead}};
    application::CancellationToken cancel = m_cancel;
    QPointer<StickBackupController> self(this);
    auto lastPost = std::make_shared<std::chrono::steady_clock::time_point>();
    VerifyHook hook = verifyHookForTesting();
    m_runWatcher.setFuture(QtConcurrent::run([archive, cancel, self, lastPost, hook, verified,
                                              options = baseOptions()]() mutable {
        auto result = std::make_shared<RunResult>();
        result->activity = QStringLiteral("verify");
        if (hook) {
            hook(archive, cancel);
        }
        result->verified = verified;
        result->verified[QStringLiteral("stamp")] = stampOf(verified.value(QStringLiteral("path")).toString());
        result->verify = BackupStick::verify(archive, cancel, [self, lastPost](std::uint64_t done, std::uint64_t total) {
            auto now = std::chrono::steady_clock::now();
            if (done != total && now - *lastPost < std::chrono::milliseconds(100)) {
                return;
            }
            *lastPost = now;
            QMetaObject::invokeMethod(
                self,
                [self, done, total] {
                    if (self) {
                        self->applySimpleProgress(QStringLiteral("verifying"), static_cast<qlonglong>(done),
                                                  static_cast<qlonglong>(total));
                    }
                },
                Qt::QueuedConnection);
        });
        if (result->verify.error.empty() && !result->verify.ok) {
            QString refusal =
                QString::fromStdString(application::refusalFor(archive, application::ArchiveAction::Delete));
            // A name just typed may be another stick's backup: not this
            // page's to delete.
            const application::StickBackupDescription whose = application::RestoreStickBackup::describe(archive);
            if (refusal.isEmpty() && whose.error.empty()
                && application::identifiersDecide(options, whose.stickIdentifier, whose.stickLabel) == false) {
                refusal = QStringLiteral("This is a backup of another stick, \"%1\", so it is not deleted here. To delete "
                                         "it, open Manage Backups.")
                              .arg(QString::fromStdString(whose.stickLabel));
            }
            result->verified[QStringLiteral("deleteRefusal")] = refusal;
        }
        return result;
    }));
}

QVariantMap StickBackupController::compactionPreflight()
{
    const fs::path archive = pathFromQString(m_archivePath);
    application::CompactionPreflight pre;
    // Only a backup under the name the page points at is compacted. With
    // none there (a name typed since the page last looked) this is a
    // refusal, which the page answers by looking again, not an archive
    // that "could not be checked". symlink_status, not exists(): a dead
    // link is there, and CompactStickBackup::preflight says why it is not
    // compacted (refusalFor, in compact_stick_backup.cpp).
    std::error_code ec;
    if (m_archivePath.isEmpty() || fs::symlink_status(archive, ec).type() == fs::file_type::not_found) {
        pre.refused = "There is no backup under this name yet, so there is nothing to compact. Back Up Now makes one.";
    } else {
        pre = CompactStickBackup::preflight(archive);
    }
    QVariantMap map;
    map["error"] = QString::fromStdString(pre.error);
    map["refused"] = QString::fromStdString(pre.refused);
    if (!pre.refused.empty()) {
        setErrorMessage(QString::fromStdString(pre.refused));
    }
    map["archiveBytes"] = static_cast<qlonglong>(pre.archiveBytes);
    map["liveBytes"] = static_cast<qlonglong>(pre.liveBytes);
    map["deadBytes"] = static_cast<qlonglong>(pre.deadBytes);
    map["reclaimableBytes"] = static_cast<qlonglong>(pre.reclaimableBytes);
    map["compactedBytes"] = static_cast<qlonglong>(pre.compactedBytes);
    map["ratio"] = pre.deadRatio;
    map["suggested"] = pre.suggested;
    map["requiredFreeBytes"] = static_cast<qlonglong>(pre.requiredFreeBytes);
    if (pre.availableFreeBytes) {  // left out when it could not be measured
        map["availableFreeBytes"] = static_cast<qlonglong>(*pre.availableFreeBytes);
    }
    map["enoughFreeSpace"] = pre.enoughFreeSpace;
    return map;
}

void StickBackupController::compact()
{
    if (busy() || m_pending) {
        return;
    }
    if (!enterDirectWrite([this] { compact(); }, DirectWriteHold::Kind::Exclusive,
                          QStringLiteral("archive-compact"))) {
        return;
    }
    // The archive is written anew: not the one a Carry On was offered for.
    m_rerun.cancel();
    setErrorMessage({});
    setStatusMessage({});
    setActivity(QStringLiteral("compact"));
    resetProgress();
    m_cancel = application::CancellationToken();
    CompactStickBackupOptions options;
    options.archivePath = pathFromQString(m_archivePath);
    options.cancel = m_cancel;
    QPointer<StickBackupController> self(this);
    auto lastPost = std::make_shared<std::chrono::steady_clock::time_point>();
    options.onProgress = [self, lastPost](std::uint64_t done, std::uint64_t total) {
        auto now = std::chrono::steady_clock::now();
        if (done != total && now - *lastPost < std::chrono::milliseconds(100)) {
            return;
        }
        *lastPost = now;
        QMetaObject::invokeMethod(
            self,
            [self, done, total] {
                if (self) {
                    self->applySimpleProgress(QStringLiteral("compacting"), static_cast<qlonglong>(done),
                                              static_cast<qlonglong>(total));
                }
            },
            Qt::QueuedConnection);
    };
    // Awake while the archive is rewritten: see SleepInhibitor.
    auto keepAwake = SleepInhibitor::hold(QStringLiteral("Compacting a stick backup"));
    m_runWatcher.setFuture(QtConcurrent::run([keepAwake, options, archive = m_archivePath]() {
        auto result = std::make_shared<RunResult>();
        result->activity = QStringLiteral("compact");
        result->compactedArchive = archive;
        result->compaction = CompactStickBackup::execute(options);
        return result;
    }));
}

void StickBackupController::openArchiveFolder()
{
    QString folder = QFileInfo(m_archivePath).absolutePath();
    QDir().mkpath(folder);
    QDesktopServices::openUrl(QUrl::fromLocalFile(folder));
}

void StickBackupController::replaceCollidingBackup()
{
    if (m_nameCollidedWith.isEmpty() || busy()) {
        return;
    }
    // Delete the other stick's archive, then start again from the plain
    // name. Deleting and writing afresh rather than updating in place is
    // the point: an update would keep that stick's manifest and call
    // every one of its files removed, producing something that looks
    // like a backup of neither stick.
    const QString colliding = m_collidedArchivePath;
    const fs::path archive = pathFromQString(colliding);
    const auto refuse = [this](const QString &message) {
        setErrorMessage(message);
        emit actionFeedback(m_errorMessage, true);
    };
    // Whose backup it is was decided with the stick there. With the stick
    // pulled, its own backup looked like another one's (#249).
    std::error_code libraryEc;
    const infrastructure::DirectoryReader library(
        pathFromQString(m_enginePath.isEmpty() ? m_rekordboxPath : m_enginePath), libraryEc);
    if (libraryEc) {
        refuse(QStringLiteral("The stick could not be read, so %1 was not replaced.").arg(QFileInfo(colliding).fileName()));
        return;
    }
    const auto info = readStick(m_stickRoot, m_stickLabel.toStdString());
    // Only by the stick's own identifier. Label and size are what another
    // stick can share, and there the person was asked.
    if (!info.stickIdentifier.empty() && m_collidedStickIdentifier == info.stickIdentifier
        && !infrastructure::system::isFallbackStickIdentifier(info.stickIdentifier, m_stickLabel.toStdString())) {
        refuse(QStringLiteral("%1 is this stick's own backup, so it was not replaced.").arg(QFileInfo(colliding).fileName()));
        m_nameCollidedWith.clear();
        m_archiveAttempt = 1;
        m_archivePath = colliding;
        emit configuredChanged();
        refreshPreview(true);
        return;
    }
    // As Manage Backups deletes one: under the archive's own lock, so not
    // while something writes it, with its journal, and not a write-protected
    // one or a link. One that is gone by now is as good as deleted.
    //
    // Only the backup the dialog named: another may have the file by now.
    // Asked with that lock held, so that none can come in between.
    QString another;
    const application::DeleteStickBackupResult result = application::ManageStickBackups::remove(archive, [&] {
        const application::StickBackupDescription now = application::RestoreStickBackup::describe(archive);
        if (!now.error.empty()) {
            another = QStringLiteral("%1 could not be read, so it was not replaced.").arg(QFileInfo(colliding).fileName());
        } else if (now.stickIdentifier != m_collidedStickIdentifier) {
            another = QStringLiteral("%1 is no longer the backup of %2, so it was not replaced.")
                          .arg(QFileInfo(colliding).fileName(), m_nameCollidedWith);
        }
        return another.isEmpty();
    });
    if (result.status == application::DeleteStickBackupResult::Status::Changed) {
        refuse(another);
        return;
    }
    if (result.status != application::DeleteStickBackupResult::Status::Deleted
        && result.status != application::DeleteStickBackupResult::Status::Gone) {
        // Named: "this backup" is the other stick's here.
        refuse(QFileInfo(colliding).fileName() + QStringLiteral(" was not replaced. ")
               + QString::fromStdString(result.message));
        return;
    }

    setErrorMessage({});
    m_nameCollidedWith.clear();
    m_archiveAttempt = 1;
    m_archivePath = colliding;
    emit configuredChanged();
    refreshPreview(true);
}

void StickBackupController::openChangelog()
{
    QString error;
    const QString path = writeChangelogFile(pathFromQString(m_archivePath), &error);
    if (path.isEmpty()) {
        emit actionFeedback(error, true);
        return;
    }
    QDesktopServices::openUrl(QUrl::fromLocalFile(path));
}

void StickBackupController::finishOutcome(const BackupStickOutcome &outcome)
{
    QString bytes = QString::number(static_cast<double>(outcome.bytesRead) / (1024.0 * 1024.0), 'f', 1) + QStringLiteral(" MiB");
    switch (outcome.status) {
    case BackupOutcomeStatus::Complete: {
        // First: it says how to finish what the stick is waiting for (#481).
        if (!outcome.unfinishedRestore.empty()) {
            setStatusMessage(QString::fromStdString(outcome.unfinishedRestore));
            emit actionFeedback(m_statusMessage, true);
            break;
        }
        if (const std::string notRead = application::notReadHeadline(outcome); !notRead.empty()) {
            setStatusMessage(QString::fromStdString(notRead));
            emit actionFeedback(m_statusMessage, true);
            break;
        }
        // Warnings that are neither unread nor kept-old (a skipped link, a
        // file that could not be opened, a fingerprint that could not be
        // taken): the run completed, but "done" alone would hide them (#403).
        if (!outcome.warnings.empty()) {
            const int warningCount = static_cast<int>(outcome.warnings.size());
            setStatusMessage(tr("Backup finished with %1: %2 added, %3 changed, %4 removed (%5 read from the stick). "
                                "Some files were skipped or could not be checked. See Full Stick Backup for details.")
                                 .arg(warningCountText(warningCount))
                                 .arg(outcome.added)
                                 .arg(outcome.changed)
                                 .arg(outcome.removed)
                                 .arg(bytes));
            emit actionFeedback(m_statusMessage, true);
            break;
        }
        setStatusMessage(QStringLiteral("Backup complete and verified: %1 added, %2 changed, %3 removed (%4 read from the stick).")
                             .arg(outcome.added)
                             .arg(outcome.changed)
                             .arg(outcome.removed)
                             .arg(bytes));
        emit actionFeedback(m_statusMessage, false);
        break;
    }
    case BackupOutcomeStatus::NothingToDo:
        // The walk still raised its warnings (a skipped link, an entry it
        // could not look at), and "nothing changed" alone would hide them
        // (#403).
        if (!outcome.warnings.empty()) {
            const int warningCount = static_cast<int>(outcome.warnings.size());
            setStatusMessage(tr("Nothing changed since the last backup, but the run finished with %1. "
                                "Some files were skipped or could not be checked. See Full Stick Backup for details.")
                                 .arg(warningCountText(warningCount)));
            emit actionFeedback(m_statusMessage, true);
            break;
        }
        setStatusMessage(QStringLiteral("Nothing changed since the last backup."));
        emit actionFeedback(m_statusMessage, false);
        break;
    case BackupOutcomeStatus::Cancelled:
        setStatusMessage(QString::fromStdString(outcome.message));
        break;
    case BackupOutcomeStatus::KeptPartial:
        if (!outcome.message.empty()) {
            setErrorMessage(QString::fromStdString(outcome.message));
            emit actionFeedback(m_errorMessage, true);
            break;
        }
        setStatusMessage(QStringLiteral("Kept. The next backup continues from here."));
        emit actionFeedback(m_statusMessage, false);
        break;
    case BackupOutcomeStatus::Discarded:
        setStatusMessage(outcome.message.empty() ? QStringLiteral("Discarded the interrupted backup.")
                                                 : QString::fromStdString(outcome.message));
        emit actionFeedback(m_statusMessage, false);
        break;
    case BackupOutcomeStatus::ConflictAborted:
    case BackupOutcomeStatus::DbTooLarge:
    case BackupOutcomeStatus::DbUnstable: {
        QString detail = QString::fromStdString(outcome.message);
        for (const std::string &warning : outcome.warnings) {
            if (warning.find("not backed up") != std::string::npos) {
                detail += (detail.isEmpty() ? QString() : QStringLiteral(" ")) + QString::fromStdString(warning);
            }
        }
        // An update that DJ software stopped took nothing out of the backup.
        const bool asItWas = outcome.status == BackupOutcomeStatus::ConflictAborted && outcome.updatedBackup;
        setStatusMessage(asItWas ? detail : QStringLiteral("Backup is incomplete: ") + detail);
        emit actionFeedback(m_statusMessage, true);
        break;
    }
    case BackupOutcomeStatus::Failed:
        setErrorMessage(QString::fromStdString(outcome.message));
        emit actionFeedback(m_errorMessage, true);
        if (outcome.anotherSticksBackup) {
            // What helps depends on where the page goes from here: the next
            // preview may say it better.
            m_anotherSticksMessage = m_errorMessage;
            setErrorMessage(m_anotherSticksMessage + QLatin1String(UnderAnotherName));
        }
        break;
    }

    // A salvage run says what it could not get, whatever else happened
    // above. This is the one number the person needs off a dying stick,
    // and it must not be buried under "Backed up 1 431 files": those
    // files are not all there.
    if (!outcome.salvaged.empty()) {
        QString said = QStringLiteral("%1 file(s) could not be read in full off this stick: ")
                           .arg(outcome.salvaged.size());
        for (std::size_t i = 0; i < outcome.salvaged.size() && i < 3; ++i) {
            const auto &entry = outcome.salvaged[i];
            said += (i == 0 ? QString() : QStringLiteral(", ")) + QString::fromStdString(entry.path)
                + QStringLiteral(" (") + humanBytes(entry.bytesSalvaged) + QStringLiteral(" of ")
                + humanBytes(entry.expectedSize) + QStringLiteral(")");
        }
        if (outcome.salvaged.size() > 3) {
            said += QStringLiteral(" and %1 more").arg(outcome.salvaged.size() - 3);
        }
        said += QStringLiteral(". The backup lists every one of them in SEABASS-SALVAGE.txt.");
        setStatusMessage(said);
        emit actionFeedback(said, true);
    }
}

void StickBackupController::onRunFinished()
{
    QString thrown;
    std::shared_ptr<RunResult> result = takeResult(m_runWatcher, &thrown);
    // Clean when the run finished without a refusal, an exception or a
    // failure; anything else leaves the mark to the settle timer.
    bool clean = thrown.isEmpty() && result && result->refusal.isEmpty();
    if (clean && result->backup) {
        const BackupOutcomeStatus st = result->backup->status;
        // KeptPartial from a plain backup means the stick went during a
        // first backup, the pulled case itself; only a keep decision is clean.
        clean = st == BackupOutcomeStatus::Complete || st == BackupOutcomeStatus::NothingToDo
            || st == BackupOutcomeStatus::Discarded
            || (st == BackupOutcomeStatus::KeptPartial && result->activity == QStringLiteral("keep"));
    } else if (clean && result->activity == QStringLiteral("compact")) {
        clean = (result->compaction.status == CompactionOutcome::Status::Compacted && result->compaction.message.empty())
            || result->compaction.status == CompactionOutcome::Status::NothingToReclaim;
    }
    m_writeHold.release(clean);
    if (m_activity == QStringLiteral("backup")) {
        // Nothing on a stick is written while the archive is on this
        // computer: a pull reruns the backup by itself. An archive on a
        // stick (this one or another) may be half written: Carry On, after
        // the check. A run that ended for its own reasons waits for nothing.
        // Only a pull counts: the run said its stick went, or a pull was
        // heard while it ran. A full disk or a locked archive is not one.
        // Writing an archive on a stick failed: that stick may have gone,
        // and the pull is usually heard only after the run ended, so it
        // waits a moment for one; with none heard, nothing waits.
        const BackupStickOutcome *backup = result ? result->backup.get() : nullptr;
        const bool stickWent = backup && backup->stickGone;
        const bool archiveStickMayHaveGone = backup && m_archiveOnAStick && backup->archiveWriteFailed;
        const bool pulled = stickWent || archiveStickMayHaveGone || m_rerun.pulledWhileRunning();
        const bool ownEnd = !thrown.isEmpty() || !result || !result->refusal.isEmpty() || !backup
                            || !endedByAPull(backup->status) || !pulled;
        m_rerun.end(!m_archiveOnAStick, stickWent || archiveStickMayHaveGone, ownEnd);
    }
    const QString activity = m_activity;
    setActivity({});
    m_lastFeedback.clear();
    // Said once whatever follows has said its line (see outcome()).
    const auto said = [this](const QString &kind) {
        if (!kind.isEmpty()) {
            emit outcome(kind, m_lastFeedback.isEmpty() ? m_statusMessage : m_lastFeedback,
                         kind == QStringLiteral("unread") ? m_lastUnread : 0);
        }
    };
    // A name typed while this run wrote its archive: the page now targets
    // the archive that name picks, before any preview below looks.
    if (m_retargetAfterRun) {
        retargetToTypedName();
    }
    if (!thrown.isEmpty()) {
        const QString what = activity == QStringLiteral("verify") ? QStringLiteral("Verify Backup")
            : activity == QStringLiteral("compact")               ? QStringLiteral("Compacting the backup")
                                                                  : QStringLiteral("The backup");
        // What was thrown last: it may hold a "%1" of its own.
        setErrorMessage(QStringLiteral("%1 did not finish: %2. Check that the drive with the backup is plugged in, then try "
                                       "again. If it says this again, make a new backup under another name.")
                            .arg(what, thrown.endsWith(QLatin1Char('.')) ? thrown.chopped(1) : thrown));
        emit actionFeedback(m_errorMessage, true);
        refreshPreview(true);
        said(QStringLiteral("failed"));
        return;
    }
    if (!result) {
        return;
    }
    if (!result->refusal.isEmpty()) {
        if (!result->otherArchive.isEmpty() && result->otherArchive != m_archivePath) {
            m_archivePath = result->otherArchive;
            forgetArchiveState();
            emit configuredChanged();
        }
        setErrorMessage(result->refusal);
        emit actionFeedback(result->refusal, true);
        refreshPreview(true);
        said(QStringLiteral("failed"));
        return;
    }
    QString kind;
    if (result->activity == QStringLiteral("backup") && result->backup) {
        if (result->backup->status == BackupOutcomeStatus::Cancelled && result->backup->pending) {
            m_pending = std::move(result->backup->pending);
            emit pendingCancelDecisionChanged();
        }
        finishOutcome(*result->backup);
        kind = m_pending ? QString() : outcomeKind(result->activity, *result->backup);
        m_lastUnread = static_cast<int>(result->backup->keptOld);
    } else if ((result->activity == QStringLiteral("keep") || result->activity == QStringLiteral("discard")) && result->backup) {
        m_pending.reset();
        emit pendingCancelDecisionChanged();
        finishOutcome(*result->backup);
        kind = outcomeKind(result->activity, *result->backup);
    } else if (result->activity == QStringLiteral("verify")) {
        const VerifyOutcome &v = result->verify;
        kind = v.error.empty() && v.ok ? QStringLiteral("done") : QStringLiteral("failed");
        if (!v.error.empty() || !v.ok) {
            // Not known good: nothing goes on with it by itself.
            m_rerun.cancel();
        }
        if (!v.error.empty()) {
            setErrorMessage(v.damagedEntries.empty()
                                ? QStringLiteral("Verification failed: ") + QString::fromStdString(v.error)
                                : damagedBackupMessage(result->verified.value(QStringLiteral("path")).toString(),
                                                       v.damagedEntries));
            emit actionFeedback(m_errorMessage, true);
            // No decision dialog here. This branch is every way verify can
            // stop without having compared the backup's contents: the
            // archive would not open, there is no backup, a checksum in it
            // is wrong, or the user cancelled. Several of those are the
            // drive or the moment, not the backup -- a disk that went away,
            // a permission, a transient read error -- and offering Delete
            // as the default there could remove an archive that is intact.
            // A wrong checksum is no proof either: a bad read gives one too.
            // The message says what failed; running Verify again is the
            // answer to all of them, and for wrong checksums it says what
            // to do when they come again.
        } else if (!v.ok) {
            // Here it is the backup and not the read: every entry was read
            // back with the right CRC, and these still are not what the
            // manifest says was written. Damage that a CRC shows, by far
            // the usual one, ends in the branch above.
            setErrorMessage(QStringLiteral("Verification found %1 damaged entr%2. This backup should not be trusted; run a new backup.")
                                .arg(v.failures.size())
                                .arg(v.failures.size() == 1 ? QStringLiteral("y") : QStringLiteral("ies")));
            emit actionFeedback(m_errorMessage, true);
            QVariantMap backup = result->verified;
            const QString readFor = backup.value(QStringLiteral("stickId")).toString();
            const QString there = EditSessionRegistry::instance()->strongStickIdentityAt(m_stickRoot);
            backup[QStringLiteral("anotherStickThere")] = !readFor.isEmpty() && !there.isEmpty() && readFor != there;
            // The file's name last: it may hold a "%1" of its own.
            emit verifyFailed(QStringLiteral("%1 file%2 in the backup \"%3\" did not match what was written.")
                                  .arg(QString::number(v.failures.size()),
                                       v.failures.size() == 1 ? QString() : QStringLiteral("s"),
                                       QFileInfo(backup.value(QStringLiteral("path")).toString()).fileName()),
                              backup);
        } else {
            setStatusMessage(QStringLiteral("Verified: %1 files, %2 MiB, every checksum matches.")
                                 .arg(v.entriesChecked)
                                 .arg(QString::number(static_cast<double>(v.bytesChecked) / (1024.0 * 1024.0), 'f', 1)));
            emit actionFeedback(m_statusMessage, false);
        }
    } else if (result->activity == QStringLiteral("compact")) {
        const CompactionOutcome &c = result->compaction;
        kind = c.status == CompactionOutcome::Status::Compacted || c.status == CompactionOutcome::Status::NothingToReclaim
            ? QStringLiteral("done")
            : c.status == CompactionOutcome::Status::Cancelled ? QStringLiteral("cancelled") : QStringLiteral("failed");
        switch (c.status) {
        case CompactionOutcome::Status::Compacted:
            setStatusMessage(QStringLiteral("Compacted: reclaimed %1 MiB.")
                                 .arg(QString::number(static_cast<double>(c.bytesBefore - c.bytesAfter) / (1024.0 * 1024.0), 'f', 1))
                             + (c.message.empty() ? QString() : QLatin1Char(' ') + QString::fromStdString(c.message)));
            emit actionFeedback(m_statusMessage, !c.message.empty());
            break;
        case CompactionOutcome::Status::NothingToReclaim:
            setStatusMessage(QStringLiteral("Nothing to reclaim."));
            emit actionFeedback(m_statusMessage, false);
            break;
        case CompactionOutcome::Status::Cancelled:
            setStatusMessage(QStringLiteral("Compaction cancelled; the backup is unchanged."));
            break;
        case CompactionOutcome::Status::Refused:
        case CompactionOutcome::Status::NotEnoughSpace:
        case CompactionOutcome::Status::Failed:
            // The drive with the backup pulled out (#232 S7c): its folder
            // is gone. The copy is put in place by one rename only once it
            // verified, so the drive holds the old backup or the new one,
            // whole either way; a leftover copy goes at the next run.
            setErrorMessage(compactionPulled(result->compactedArchive) ? compactionPulledMessage()
                                                                       : QString::fromStdString(c.message));
            emit actionFeedback(m_errorMessage, true);
            break;
        }
    }
    refreshPreview(true);
    said(kind);
}

bool StickBackupController::compactionPulled(const QString &archive)
{
    return !archive.isEmpty() && stickPathGone(QFileInfo(archive).absolutePath());
}

QString StickBackupController::compactionPulledMessage()
{
    return QStringLiteral("The drive with the backup was pulled out while the backup was compacted. The backup on it "
                          "is still whole: compacting puts its copy in place only once the copy is complete. Plug "
                          "the drive in again and compact again.");
}

bool StickBackupController::endedByAPull(BackupOutcomeStatus status)
{
    // KeptPartial and Failed are how a run ends whose stick went; every
    // other status is a run that finished, was stopped or refused itself.
    return status == BackupOutcomeStatus::KeptPartial || status == BackupOutcomeStatus::Failed;
}

void StickBackupController::carryOn()
{
    // Reads the stick again and shows what the next backup does; nothing
    // is written until the user presses Back Up.
    // Not while something runs: the offer stays for when it is done.
    if (busy() || m_pending || !m_rerun.carryOnOffered()) {
        return;
    }
    if (archiveStamp() != m_archiveAtOffer) {
        // The stamp starts with the path: another name picks another backup.
        // Read before cancel(), which clears the stamp.
        const bool otherBackup = !m_archiveAtOffer.startsWith(m_archivePath + QLatin1Char('|'));
        m_rerun.cancel();
        const QString message = otherBackup
            ? QStringLiteral("Carry On was for the backup that stopped, and another backup name is picked now. Press "
                             "Back Up Now to back up to it.")
            : QStringLiteral("The backup changed since Carry On was offered. Press Back Up Now to start the backup again.");
        setErrorMessage(message);
        emit actionFeedback(message, true);
        return;
    }
    if (m_rerun.takeCarryOn()) {
        setErrorMessage({});
        refreshPreview(true);
    }
}

void StickBackupController::dropRerun()
{
    m_rerun.cancel();
}

QString StickBackupController::archiveStamp() const
{
    return stampOf(m_archivePath);
}

QString StickBackupController::stampOf(const QString &path)
{
    if (path.isEmpty()) {
        return {};
    }
    const QFileInfo info(path);
    if (!info.exists()) {
        return path + QStringLiteral("|gone");
    }
    return path + QStringLiteral("|%1|%2").arg(info.size()).arg(info.lastModified().toMSecsSinceEpoch());
}

QString StickBackupController::archiveDriveRoot() const
{
    if (archiveOnStick()) {
        return {};
    }
    const QString root = EditSessionRegistry::instance()->listedDriveRootHolding(QFileInfo(m_archivePath).absolutePath());
    if (root.isEmpty() || application::samePath(root.toStdString(), m_stickRoot.toStdString())) {
        return {};
    }
    return root;
}

QString StickBackupController::outcomeKind(const QString &activity, const BackupStickOutcome &outcome)
{
    switch (outcome.status) {
    case BackupOutcomeStatus::Complete:
        // Finished, with holes: not "done" (finishOutcome says it as an error).
        if (outcome.keptOld > 0 || outcome.partOfStickNotRead) {
            return QStringLiteral("unread");
        }
        return outcome.notAllRead ? QStringLiteral("filesUnread") : QStringLiteral("done");
    case BackupOutcomeStatus::NothingToDo:
        return QStringLiteral("done");
    case BackupOutcomeStatus::Cancelled:
        return QStringLiteral("cancelled");
    case BackupOutcomeStatus::KeptPartial:
        // From a keep it is the answer to a cancel; from a run, the stick
        // went (a first backup keeps what it copied).
        return activity == QStringLiteral("keep") && !outcome.stickGone ? QStringLiteral("kept") : QStringLiteral("removed");
    case BackupOutcomeStatus::Discarded:
        return QStringLiteral("discarded");
    case BackupOutcomeStatus::Failed:
        return outcome.stickGone ? QStringLiteral("removedUnchanged") : QStringLiteral("failed");
    case BackupOutcomeStatus::ConflictAborted:
    case BackupOutcomeStatus::DbTooLarge:
    case BackupOutcomeStatus::DbUnstable:
        return QStringLiteral("failed");
    }
    return QStringLiteral("failed");
}

void StickBackupController::finishBackupForTesting(const QString &activity, const BackupStickOutcome &outcome)
{
    m_lastFeedback.clear();
    finishOutcome(outcome);
    const QString kind = outcomeKind(activity, outcome);
    m_lastUnread = static_cast<int>(outcome.keptOld);
    emit this->outcome(kind, m_lastFeedback.isEmpty() ? m_statusMessage : m_lastFeedback,
                       kind == QStringLiteral("unread") ? m_lastUnread : 0);
}

void StickBackupController::setErrorMessage(const QString &message)
{
    m_errorIsPreviews = false;  // the preview says so itself, after this
    if (m_errorMessage == message) {
        return;
    }
    m_errorMessage = message;
    emit errorMessageChanged();
}

// Move an archive to the filename its name implies, with the siblings
// that are derived from its path.
//
// The archive is identity: .journal and .lock are its path plus a
// suffix, and .seabass-backup-source stores the absolute path of a
// browsed one. So this refuses rather than half-moves -- a rename that
// took the archive and left the journal would produce an archive whose
// recovery record belongs to a file that no longer exists.
bool StickBackupController::renameArchiveTo(const QString &target)
{
    if (target.isEmpty() || target == m_archivePath) {
        return true;
    }
    const fs::path from = pathFromQString(m_archivePath);
    const fs::path to = pathFromQString(target);
    std::error_code ec;
    const infrastructure::Looked there = infrastructure::lookAt(from);
    if (there.notThere()) {
        // Nothing written yet: the next backup simply creates it under
        // the new name.
        m_archivePath = target;
        emit configuredChanged();
        return true;
    }
    // Not the same as nothing written: the file may well be there (#415).
    if (there.cannotTell()) {
        setErrorMessage(QStringLiteral("Could not look at the backup file, so it keeps its old name. Check the drive "
                                       "it is on, then try again."));
        emit actionFeedback(m_errorMessage, true);
        return false;
    }
    // Not fs::exists(): that follows a link, so a dead one looked free and
    // the rename replaced it. And not onto another archive's unfinished
    // journal, which would roll this one back to that one's length.
    const fs::path toJournal = BackupStick::journalPathFor(to);
    if (infrastructure::isSymlinkOrJunction(to, ec) || ec
        || fs::symlink_status(to, ec).type() != fs::file_type::not_found
        || infrastructure::entryHoldsBytes(toJournal)
        || infrastructure::entryHoldsBytes(infrastructure::stick_backup::journal::damagedListPathFor(to))) {
        // Someone else's archive already has this name. The collision
        // path handles choosing another; silently overwriting here would
        // destroy a backup.
        return false;
    }
    // Not while something writes to it, this page's own open question
    // included: that lock keeps the old name, so the next run would take a
    // free one and roll the update back under its writer.
    std::optional<infrastructure::backup::StickWriteLock> lock;
    try {
        lock.emplace(infrastructure::stick_backup::journal::lockPathFor(from));
    } catch (const std::exception &) {
        return false;
    }
    fs::rename(from, to, ec);
    if (ec) {
        setErrorMessage(QStringLiteral("Could not rename the backup file: ") + QString::fromStdString(ec.message()));
        emit actionFeedback(m_errorMessage, true);
        return false;
    }
    // The journal only exists after an interrupted run; missing is fine.
    std::error_code journalEc;
    fs::rename(pathFromQString(m_archivePath + QStringLiteral(".journal")),
                pathFromQString(target + QStringLiteral(".journal")), journalEc);
    // And the list of damaged files a kept first backup still has to have read again.
    fs::rename(pathFromQString(m_archivePath + QStringLiteral(".damaged")),
                pathFromQString(target + QStringLiteral(".damaged")), journalEc);
    // The one copy of the stick, perhaps on a FAT drive (#542). Renamed it is
    // either way: a flush that failed is told, not a rename that failed (#576).
    const std::string notSure = application::flushNewName(to, {to, from});
    m_archivePath = target;
    if (!notSure.empty()) {
        setStatusMessage(QString::fromStdString(notSure));
        emit actionFeedback(m_statusMessage, true);
    }
    emit configuredChanged();
    return true;
}

void StickBackupController::setBackupName(const QString &name)
{
    // Trimmed on the way in: a name typed with a trailing space would
    // otherwise look unchanged on screen while counting as an edit, and
    // would be written that way into the manifest.
    const QString trimmed = name.trimmed();
    if (m_backupName == trimmed) {
        // Nothing was typed. QML sends editingFinished on plain focus
        // loss too, so clicking into the box and out again must leave the
        // default a default -- otherwise the stored name a preview is
        // still fetching would never be allowed to replace it.
        return;
    }
    // Typed, so it is the person's name now and no longer the default --
    // including an empty field, which is a name deliberately cleared.
    m_backupNameIsDefault = false;
    m_backupName = trimmed;
    emit backupNameChanged();

    // The name picks the archive; it never moves one. A name with no
    // archive yet is a new backup, and this stick's backup under its old
    // name stays exactly as it is: giving a backup a new name is how a
    // second one is made. The preview says which it is, and steps off a
    // name another stick's backup already has. Not while a run is in
    // flight: that run writes the archive it started with, and the name
    // takes effect the moment it ends (onRunFinished), so a name typed
    // during a run can never turn into a quiet rename of the old archive.
    if (m_backupDirectory.isEmpty()) {
        return;
    }
    if (busy()) {
        m_retargetAfterRun = true;
        return;
    }
    retargetToTypedName();
}

void StickBackupController::retargetToTypedName()
{
    m_retargetAfterRun = false;
    // What was said was about the backup under the name before.
    setErrorMessage({});
    m_archiveChosenByName = true;
    m_archiveAttempt = 1;
    m_nameCollidedWith.clear();
    const QString before = m_archivePath;
    m_archivePath = namedArchivePath(m_archiveAttempt);
    if (m_archivePath != before) {
        // What the page knew described the archive under the old name: its
        // date, its size, its dead space. Left standing until the preview
        // below comes back (a walk of the whole stick, seconds on a real
        // one, or never when it fails), it offered Compact and Verify for
        // a file the new name does not have, and Compact then failed on
        // it. Nothing is known about this archive until that preview says.
        forgetArchiveState();
    }
    emit configuredChanged();
    refreshPreview(true);
}

void StickBackupController::forgetArchiveState()
{
    if (m_lastBackup.isEmpty() && m_sinceLastBackup.isEmpty() && m_deadSpace.isEmpty()) {
        return;
    }
    m_lastBackup.clear();
    // Its bytes to read, time and free space too: a preview of the new
    // archive that fails would otherwise leave "First backup" showing the
    // old one's small estimate, and its enoughFreeSpace deciding canBackUp.
    m_sinceLastBackup.clear();
    m_deadSpace.clear();
    emit previewChanged();
}

QString StickBackupController::namedArchivePath(int attempt) const
{
    return m_archiveChosenByName ? archivePathFor(m_backupDirectory, m_backupName, m_stickLabel, attempt)
                                 : archivePathForLabel(m_backupDirectory, m_stickLabel, attempt);
}

void StickBackupController::setStatusMessage(const QString &message)
{
    if (m_statusMessage == message) {
        return;
    }
    m_statusMessage = message;
    emit statusMessageChanged();
}

}  // namespace seabass::gui
